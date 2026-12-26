#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>

#include "d3dx_hlsl_to_msl.h"
#include "dispatch.h"
#include "memory.h"
#include "vfs.h"
#include "win32_common.h"

#include <dlfcn.h>
#include <mach/arm/thread_status.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_info.h>
#include <sys/resource.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bp::win32 {

namespace {

// ============================================================================
// Direct3D 9 Constants & Guest Struct Definitions (32-bit x86 ABI)
// ============================================================================

constexpr uint32_t S_OK_VAL               = 0x00000000u;
constexpr uint32_t E_FAIL_VAL             = 0x80004005u;
constexpr uint32_t D3DERR_INVALIDCALL     = 0x8876086Cu;
constexpr uint32_t D3DERR_NOTAVAILABLE    = 0x8876086Au;
constexpr uint32_t D3DERR_NOTFOUND        = 0x88760866u;

constexpr uint32_t BP_SHADER_MAGIC        = 0x38485042u; // "BPH8" (+ D3D9 half-pixel center compensation in BpVsState)

// D3DFORMAT values
constexpr uint32_t D3DFMT_R8G8B8          = 20;
constexpr uint32_t D3DFMT_A8R8G8B8        = 21;
constexpr uint32_t D3DFMT_X8R8G8B8        = 22;
constexpr uint32_t D3DFMT_R5G6B5          = 23;
constexpr uint32_t D3DFMT_X1R5G5B5        = 24;
constexpr uint32_t D3DFMT_A1R5G5B5        = 25;
constexpr uint32_t D3DFMT_A4R4G4B4        = 26;
constexpr uint32_t D3DFMT_A8              = 28;
constexpr uint32_t D3DFMT_A2B10G10R10     = 31;
constexpr uint32_t D3DFMT_A8B8G8R8        = 32;
constexpr uint32_t D3DFMT_X8B8G8R8        = 33;
constexpr uint32_t D3DFMT_G16R16          = 34;
constexpr uint32_t D3DFMT_A2R10G10B10     = 35;
constexpr uint32_t D3DFMT_A16B16G16R16    = 36;
constexpr uint32_t D3DFMT_L8              = 50;
constexpr uint32_t D3DFMT_A8L8            = 51;
constexpr uint32_t D3DFMT_V8U8            = 60;
constexpr uint32_t D3DFMT_Q8W8V8U8        = 63;
constexpr uint32_t D3DFMT_D16_LOCKABLE    = 70;
constexpr uint32_t D3DFMT_D32             = 71;
constexpr uint32_t D3DFMT_D24S8           = 75;
constexpr uint32_t D3DFMT_D24X8           = 77;
constexpr uint32_t D3DFMT_D16             = 80;
constexpr uint32_t D3DFMT_L16             = 81;
constexpr uint32_t D3DFMT_INDEX32         = 102;
constexpr uint32_t D3DFMT_R16F            = 111;
constexpr uint32_t D3DFMT_G16R16F         = 112;
constexpr uint32_t D3DFMT_A16B16G16R16F   = 113;
constexpr uint32_t D3DFMT_R32F            = 114;
constexpr uint32_t D3DFMT_G32R32F         = 115;
constexpr uint32_t D3DFMT_A32B32G32R32F   = 116;
constexpr uint32_t D3DFMT_DXT1            = 0x31545844u; // 'DXT1'
constexpr uint32_t D3DFMT_DXT2            = 0x32545844u;
constexpr uint32_t D3DFMT_DXT3            = 0x33545844u; // 'DXT3'
constexpr uint32_t D3DFMT_DXT4            = 0x34545844u;
constexpr uint32_t D3DFMT_DXT5            = 0x35545844u; // 'DXT5'
constexpr uint32_t D3DFMT_INTZ            = 0x5A544E49u; // 'INTZ'
constexpr uint32_t D3DFMT_RAWZ            = 0x5A574152u; // 'RAWZ'
constexpr uint32_t D3DFMT_DF16            = 0x36314644u; // 'DF16'
constexpr uint32_t D3DFMT_DF24            = 0x34324644u; // 'DF24'
constexpr uint32_t D3DFMT_NULL            = 0x4C4C554Eu; // 'NULL'
constexpr uint32_t D3DFMT_ATI1            = 0x31495441u;
constexpr uint32_t D3DFMT_ATI2            = 0x32495441u;

bool is_depth_format(uint32_t fmt) {
    return fmt == D3DFMT_D24S8 || fmt == D3DFMT_D24X8 || fmt == D3DFMT_D16 ||
           fmt == D3DFMT_D16_LOCKABLE || fmt == D3DFMT_D32 || fmt == D3DFMT_INTZ;
}

bool is_compressed_format(uint32_t fmt) {
    return fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3 ||
           fmt == D3DFMT_DXT4 || fmt == D3DFMT_DXT5 ||
           fmt == D3DFMT_ATI1 || fmt == D3DFMT_ATI2;
}

MTLPixelFormat d3d_to_mtl_format(uint32_t fmt) {
    switch (fmt) {
        case D3DFMT_A8R8G8B8:
        case D3DFMT_X8R8G8B8:      return MTLPixelFormatBGRA8Unorm;
        case D3DFMT_A8B8G8R8:
        case D3DFMT_X8B8G8R8:      return MTLPixelFormatRGBA8Unorm;
        case D3DFMT_R5G6B5:
        case D3DFMT_A1R5G5B5:
        case D3DFMT_X1R5G5B5:
        case D3DFMT_A4R4G4B4:
        case D3DFMT_R8G8B8:        return MTLPixelFormatBGRA8Unorm; // CPU-converted on unlock
        case D3DFMT_A8:            return MTLPixelFormatA8Unorm;
        case D3DFMT_L8:            return MTLPixelFormatR8Unorm;
        case D3DFMT_A8L8:          return MTLPixelFormatRG8Unorm;
        case D3DFMT_L16:           return MTLPixelFormatR16Unorm;
        case D3DFMT_V8U8:          return MTLPixelFormatRG8Snorm;
        case D3DFMT_Q8W8V8U8:      return MTLPixelFormatRGBA8Snorm;
        case D3DFMT_G16R16:        return MTLPixelFormatRG16Unorm;
        case D3DFMT_A2B10G10R10:   return MTLPixelFormatRGB10A2Unorm;
        case D3DFMT_A2R10G10B10:   return MTLPixelFormatBGR10A2Unorm;
        case D3DFMT_A16B16G16R16:  return MTLPixelFormatRGBA16Unorm;
        case D3DFMT_R16F:          return MTLPixelFormatR16Float;
        case D3DFMT_G16R16F:       return MTLPixelFormatRG16Float;
        case D3DFMT_A16B16G16R16F: return MTLPixelFormatRGBA16Float;
        case D3DFMT_R32F:          return MTLPixelFormatR32Float;
        case D3DFMT_G32R32F:       return MTLPixelFormatRG32Float;
        case D3DFMT_A32B32G32R32F: return MTLPixelFormatRGBA32Float;
        case D3DFMT_DXT1:          return MTLPixelFormatBC1_RGBA;
        case D3DFMT_DXT2:
        case D3DFMT_DXT3:          return MTLPixelFormatBC2_RGBA;
        case D3DFMT_DXT4:
        case D3DFMT_DXT5:          return MTLPixelFormatBC3_RGBA;
        case D3DFMT_ATI1:          return MTLPixelFormatBC4_RUnorm;
        case D3DFMT_ATI2:          return MTLPixelFormatBC5_RGUnorm;
        case D3DFMT_D24S8:
        case D3DFMT_D24X8:
        case D3DFMT_D32:
        case D3DFMT_INTZ:          return MTLPixelFormatDepth32Float_Stencil8;
        case D3DFMT_D16:
        case D3DFMT_D16_LOCKABLE:  return MTLPixelFormatDepth16Unorm;
        case D3DFMT_NULL:          return MTLPixelFormatBGRA8Unorm;
        default:                   return MTLPixelFormatBGRA8Unorm;
    }
}

bool get_d3d_swizzle(uint32_t fmt, MTLTextureSwizzleChannels& out_sw) {
    if (fmt == D3DFMT_L8 || fmt == D3DFMT_L16) {
        out_sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        return true;
    } else if (fmt == D3DFMT_A8L8) {
        out_sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleGreen);
        return true;
    } else if (fmt == D3DFMT_X8R8G8B8 || fmt == D3DFMT_X8B8G8R8) {
        out_sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleOne);
        return true;
    } else if (fmt == D3DFMT_INTZ) {
        out_sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleRed);
        return true;
    } else if (fmt == D3DFMT_V8U8) {
        out_sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleOne, MTLTextureSwizzleOne);
        return true;
    }
    return false;
}

void apply_d3d_swizzle(MTLTextureDescriptor* td, uint32_t fmt) {
    MTLTextureSwizzleChannels sw{};
    if (!get_d3d_swizzle(fmt, sw)) return;
    // Metal forbids non-identity swizzle directly on MTLTextureUsageRenderTarget textures;
    // defer swizzling to a lazy PixelFormatView for render targets instead!
    if (td.usage & MTLTextureUsageRenderTarget) {
        td.usage |= MTLTextureUsagePixelFormatView;
    } else {
        td.swizzle = sw;
    }
}

MTLPixelFormat srgb_view_format_for(MTLPixelFormat pf) {
    switch (pf) {
        case MTLPixelFormatBGRA8Unorm: return MTLPixelFormatBGRA8Unorm_sRGB;
        case MTLPixelFormatRGBA8Unorm: return MTLPixelFormatRGBA8Unorm_sRGB;
        case MTLPixelFormatBC1_RGBA:   return MTLPixelFormatBC1_RGBA_sRGB;
        case MTLPixelFormatBC2_RGBA:   return MTLPixelFormatBC2_RGBA_sRGB;
        case MTLPixelFormatBC3_RGBA:   return MTLPixelFormatBC3_RGBA_sRGB;
        default:                       return MTLPixelFormatInvalid;
    }
}

bool is_mtl_format_msaa_resolvable(MTLPixelFormat pf) {
    switch (pf) {
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
        case MTLPixelFormatR16Float:
        case MTLPixelFormatRG16Float:
        case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatR16Unorm:
        case MTLPixelFormatRG16Unorm:
        case MTLPixelFormatRGBA16Unorm:
        case MTLPixelFormatR8Unorm:
        case MTLPixelFormatRG8Unorm:
            return true;
        default:
            return false;
    }
}

bool is_mtl_format_renderable(MTLPixelFormat pf) {
    switch (pf) {
        case MTLPixelFormatA8Unorm:
        case MTLPixelFormatBC1_RGBA:
        case MTLPixelFormatBC1_RGBA_sRGB:
        case MTLPixelFormatBC2_RGBA:
        case MTLPixelFormatBC2_RGBA_sRGB:
        case MTLPixelFormatBC3_RGBA:
        case MTLPixelFormatBC3_RGBA_sRGB:
        case MTLPixelFormatBC4_RUnorm:
        case MTLPixelFormatBC5_RGUnorm:
            return false;
        default:
            return true;
    }
}

bool can_mtl_generate_mipmaps(MTLPixelFormat pf) {
    switch (pf) {
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Snorm:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
        case MTLPixelFormatR8Unorm:
        case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Snorm:
        case MTLPixelFormatR16Unorm:
        case MTLPixelFormatRG16Unorm:
        case MTLPixelFormatRGBA16Unorm:
        case MTLPixelFormatR16Float:
        case MTLPixelFormatRG16Float:
        case MTLPixelFormatRGBA16Float:
            return true;
        default:
            return false;
    }
}

uint32_t mtl_format_bytes_per_pixel(MTLPixelFormat pf) {
    switch (pf) {
        case MTLPixelFormatA8Unorm:
        case MTLPixelFormatR8Unorm:           return 1;
        case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Snorm:
        case MTLPixelFormatR16Unorm:
        case MTLPixelFormatR16Float:          return 2;
        case MTLPixelFormatBGRA8Unorm:
        case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Unorm:
        case MTLPixelFormatRGBA8Unorm_sRGB:
        case MTLPixelFormatRGBA8Snorm:
        case MTLPixelFormatRGB10A2Unorm:
        case MTLPixelFormatBGR10A2Unorm:
        case MTLPixelFormatRG16Unorm:
        case MTLPixelFormatRG16Float:
        case MTLPixelFormatR32Float:          return 4;
        case MTLPixelFormatRGBA16Unorm:
        case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRG32Float:         return 8;
        case MTLPixelFormatRGBA32Float:       return 16;
        default:                              return 4;
    }
}

bool is_mtl_float32_format(MTLPixelFormat pf) {
    return pf == MTLPixelFormatR32Float ||
           pf == MTLPixelFormatRG32Float ||
           pf == MTLPixelFormatRGBA32Float;
}

uint8_t normalize_sample_count(id<MTLDevice> dev, uint32_t ms_type) {
    if (ms_type <= 1) return 1;
    if (dev && [dev supportsTextureSampleCount:ms_type]) {
        return static_cast<uint8_t>(ms_type);
    }
    for (uint32_t s = 8; s >= 2; s >>= 1) {
        if (s <= ms_type && dev && [dev supportsTextureSampleCount:s]) {
            return static_cast<uint8_t>(s);
        }
    }
    return 1;
}

double srgb_to_linear_channel(double c) {
    return (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
}

const char* d3d_fmt_name(uint32_t fmt) {
    switch (fmt) {
        case D3DFMT_A8R8G8B8:      return "A8R8G8B8";
        case D3DFMT_X8R8G8B8:      return "X8R8G8B8";
        case D3DFMT_A8B8G8R8:      return "A8B8G8R8";
        case D3DFMT_X8B8G8R8:      return "X8B8G8R8";
        case D3DFMT_R5G6B5:        return "R5G6B5";
        case D3DFMT_A1R5G5B5:      return "A1R5G5B5";
        case D3DFMT_X1R5G5B5:      return "X1R5G5B5";
        case D3DFMT_A4R4G4B4:      return "A4R4G4B4";
        case D3DFMT_R8G8B8:        return "R8G8B8";
        case D3DFMT_A8:            return "A8";
        case D3DFMT_L8:            return "L8";
        case D3DFMT_A8L8:          return "A8L8";
        case D3DFMT_L16:           return "L16";
        case D3DFMT_V8U8:          return "V8U8";
        case D3DFMT_Q8W8V8U8:      return "Q8W8V8U8";
        case D3DFMT_G16R16:        return "G16R16";
        case D3DFMT_A2B10G10R10:   return "A2B10G10R10";
        case D3DFMT_A2R10G10B10:   return "A2R10G10B10";
        case D3DFMT_A16B16G16R16:  return "A16B16G16R16";
        case D3DFMT_R16F:          return "R16F";
        case D3DFMT_G16R16F:       return "G16R16F";
        case D3DFMT_A16B16G16R16F: return "A16B16G16R16F";
        case D3DFMT_R32F:          return "R32F";
        case D3DFMT_G32R32F:       return "G32R32F";
        case D3DFMT_A32B32G32R32F: return "A32B32G32R32F";
        case D3DFMT_DXT1:          return "DXT1";
        case D3DFMT_DXT3:          return "DXT3";
        case D3DFMT_DXT5:          return "DXT5";
        case D3DFMT_D24S8:         return "D24S8";
        case D3DFMT_D24X8:         return "D24X8";
        case D3DFMT_D16:           return "D16";
        case D3DFMT_INTZ:          return "INTZ";
        case D3DFMT_NULL:          return "NULL";
        default:                   return "OTHER";
    }
}

const char* d3d_prim_name(uint32_t pt) {
    switch (pt) {
        case 1: return "POINTLIST";
        case 2: return "LINELIST";
        case 3: return "LINESTRIP";
        case 4: return "TRILIST";
        case 5: return "TRISTRIP";
        case 6: return "TRIFAN";
        default: return "PRIM?";
    }
}

const char* d3d_filt_name(uint32_t f) {
    switch (f) {
        case 0: return "NONE";
        case 1: return "POINT";
        case 2: return "LINEAR";
        case 3: return "ANISO";
        default: return "?";
    }
}

const char* d3d_addr_name(uint32_t a) {
    switch (a) {
        case 1: return "WRAP";
        case 2: return "MIRR";
        case 3: return "CLAMP";
        case 4: return "BORD";
        case 5: return "M1";
        default: return "?";
    }
}

static float half_to_float(uint16_t h) {
    uint32_t s = (static_cast<uint32_t>(h) & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x03FFu;
    uint32_t f = 0;
    if (e == 0) {
        if (m == 0) f = s;
        else {
            float v = std::ldexp(static_cast<float>(m), -24);
            return s ? -v : v;
        }
    } else if (e == 31) {
        f = s | 0x7F800000u | (m << 13);
    } else {
        f = s | ((e + 112u) << 23) | (m << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &f, 4);
    return out;
}

static bool save_mtl_texture_png(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                                 id<MTLTexture> tex, uint32_t slice, uint32_t level,
                                 const std::string& path,
                                 id<MTLFunction> blit_vs_fn = nil,
                                 id<MTLFunction> resolve_ps_fn = nil,
                                 id<MTLFunction> resolve_pt_fn = nil,
                                 id<MTLFunction> resolve_depth_fn = nil) {
    if (!dev || !queue || !tex) return false;
    MTLPixelFormat pf = tex.pixelFormat;
    uint32_t bpp = 0;
    bool is_depth32 = (pf == MTLPixelFormatDepth32Float_Stencil8 || pf == MTLPixelFormatDepth32Float);
    if (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB ||
        pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB ||
        pf == MTLPixelFormatR32Float || is_depth32) bpp = 4;
    else if (pf == MTLPixelFormatRGBA16Float) bpp = 8;
    else if (pf == MTLPixelFormatRG16Float) bpp = 4;
    else if (pf == MTLPixelFormatR16Float) bpp = 2;
    else if (pf == MTLPixelFormatR8Unorm) bpp = 1;
    else return false;

    uint32_t w = std::max(1u, static_cast<uint32_t>(tex.width) >> level);
    uint32_t h = std::max(1u, static_cast<uint32_t>(tex.height) >> level);

    // Metal forbids copyFromTexture:toBuffer: on MTLTextureType2DMultisample; resolve to 1x first.
    id<MTLTexture> read_tex = tex;
    uint32_t read_slice = slice;
    uint32_t read_level = level;
    if (tex.sampleCount > 1) {
        MTLPixelFormat tmp_pf = is_depth32 ? MTLPixelFormatR32Float : pf;
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tmp_pf
                                                                                      width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> tmp = [dev newTextureWithDescriptor:td];
        if (!tmp) return false;
        id<MTLCommandBuffer> rcb = [queue commandBuffer];
        if (!is_depth32 && is_mtl_format_msaa_resolvable(pf)) {
            MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = tex;
            rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
            rpd.colorAttachments[0].resolveTexture = tmp;
            id<MTLRenderCommandEncoder> renc = [rcb renderCommandEncoderWithDescriptor:rpd];
            [renc endEncoding];
        } else {
            id<MTLFunction> rps = is_depth32 ? resolve_depth_fn : (is_mtl_float32_format(pf) ? resolve_pt_fn : resolve_ps_fn);
            if (!blit_vs_fn || !rps) return false;
            MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
            pd.vertexFunction = blit_vs_fn;
            pd.fragmentFunction = rps;
            pd.colorAttachments[0].pixelFormat = tmp_pf;
            NSError* rerr = nil;
            id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:pd error:&rerr];
            if (!rpso) return false;
            MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = tmp;
            rpd.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> renc = [rcb renderCommandEncoderWithDescriptor:rpd];
            [renc setRenderPipelineState:rpso];
            float params[8] = { 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f };
            [renc setVertexBytes:params length:sizeof(params) atIndex:0];
            [renc setFragmentTexture:tex atIndex:0];
            [renc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [renc endEncoding];
        }
        [rcb commit];
        [rcb waitUntilCompleted];
        read_tex = tmp;
        read_slice = 0;
        read_level = 0;
        if (is_depth32) {
            pf = MTLPixelFormatR32Float;
            is_depth32 = false;
        }
    }

    uint32_t bpr = w * bpp;
    id<MTLBuffer> rb = [dev newBufferWithLength:(static_cast<size_t>(bpr) * h) options:MTLResourceStorageModeShared];
    if (!rb) return false;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    MTLBlitOption bopt = (pf == MTLPixelFormatDepth32Float_Stencil8) ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    [bl copyFromTexture:read_tex sourceSlice:read_slice sourceLevel:read_level
           sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
               toBuffer:rb destinationOffset:0
      destinationBytesPerRow:bpr destinationBytesPerImage:(bpr * h)
                options:bopt];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u, 255u);
    const uint8_t* src = static_cast<const uint8_t*>(rb.contents);
    auto f_to_u8 = [](float v) -> uint8_t {
        if (!std::isfinite(v)) return 0;
        float c = std::clamp(v, 0.0f, 1.0f);
        return static_cast<uint8_t>(std::lround(c * 255.0f));
    };
    size_t npix = static_cast<size_t>(w) * h;
    if (pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB) {
        for (size_t i = 0; i < npix; ++i) {
            rgba[i * 4 + 0] = src[i * 4 + 2];
            rgba[i * 4 + 1] = src[i * 4 + 1];
            rgba[i * 4 + 2] = src[i * 4 + 0];
            rgba[i * 4 + 3] = 255;
        }
    } else if (pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB) {
        for (size_t i = 0; i < npix; ++i) {
            rgba[i * 4 + 0] = src[i * 4 + 0];
            rgba[i * 4 + 1] = src[i * 4 + 1];
            rgba[i * 4 + 2] = src[i * 4 + 2];
            rgba[i * 4 + 3] = 255;
        }
    } else if (pf == MTLPixelFormatRGBA16Float) {
        const uint16_t* hp = reinterpret_cast<const uint16_t*>(src);
        for (size_t i = 0; i < npix; ++i) {
            rgba[i * 4 + 0] = f_to_u8(half_to_float(hp[i * 4 + 0]));
            rgba[i * 4 + 1] = f_to_u8(half_to_float(hp[i * 4 + 1]));
            rgba[i * 4 + 2] = f_to_u8(half_to_float(hp[i * 4 + 2]));
            rgba[i * 4 + 3] = 255;
        }
    } else if (pf == MTLPixelFormatRG16Float) {
        const uint16_t* hp = reinterpret_cast<const uint16_t*>(src);
        for (size_t i = 0; i < npix; ++i) {
            rgba[i * 4 + 0] = f_to_u8(half_to_float(hp[i * 2 + 0]));
            rgba[i * 4 + 1] = f_to_u8(half_to_float(hp[i * 2 + 1]));
            rgba[i * 4 + 2] = 0;
            rgba[i * 4 + 3] = 255;
        }
    } else if (pf == MTLPixelFormatR16Float) {
        const uint16_t* hp = reinterpret_cast<const uint16_t*>(src);
        for (size_t i = 0; i < npix; ++i) {
            uint8_t v = f_to_u8(half_to_float(hp[i]));
            rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = v;
            rgba[i * 4 + 3] = 255;
        }
    } else if (pf == MTLPixelFormatR32Float || is_depth32) {
        const float* fp = reinterpret_cast<const float*>(src);
        for (size_t i = 0; i < npix; ++i) {
            uint8_t v = f_to_u8(fp[i]);
            rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = v;
            rgba[i * 4 + 3] = 255;
        }
    } else if (pf == MTLPixelFormatR8Unorm) {
        for (size_t i = 0; i < npix; ++i) {
            rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = src[i];
            rgba[i * 4 + 3] = 255;
        }
    }

    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef prov = CGDataProviderCreateWithData(nullptr, rgba.data(), rgba.size(), nullptr);
        CGImageRef img = CGImageCreate(w, h, 8, 32, w * 4u, cs,
                                       static_cast<CGBitmapInfo>(kCGBitmapByteOrderDefault) |
                                           static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipLast),
                                       prov, nullptr, false, kCGRenderingIntentDefault);
        NSString* nspath = [NSString stringWithUTF8String:path.c_str()];
        CFURLRef url = (__bridge CFURLRef)[NSURL fileURLWithPath:nspath];
        CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, nullptr);
        bool ok = false;
        if (dest && img) {
            CGImageDestinationAddImage(dest, img, nullptr);
            ok = CGImageDestinationFinalize(dest);
        }
        if (dest) CFRelease(dest);
        if (img) CGImageRelease(img);
        if (prov) CGDataProviderRelease(prov);
        if (cs) CGColorSpaceRelease(cs);
        return ok;
    }
}

static std::string make_shader_debug_label(const std::string& entry, const std::string& profile,
                                           const bp::d3d9::TranspileResult& tr) {
    std::string lbl = entry + "/" + (tr.is_pixel ? "ps" : "vs");
    if (!profile.empty() && profile != "ShaderCache") lbl = entry + "/" + profile;
    std::string syms;
    int cnt = 0;
    for (const auto& rc : tr.constants) {
        if (rc.reg_set == bp::d3d9::ConstantRegisterSet::Sampler) {
            if (cnt > 0) syms += ",";
            syms += rc.name;
            if (++cnt >= 4) break;
        }
    }
    if (cnt == 0) {
        for (const auto& rc : tr.constants) {
            if (cnt > 0) syms += ",";
            syms += rc.name;
            if (++cnt >= 3) break;
        }
    }
    if (!syms.empty()) lbl += "[" + syms + "]";
    return lbl;
}

static std::atomic<bool> g_inspect_requested{false};
static std::atomic<bool> g_perf_requested{false};
static std::atomic<uint64_t> g_pacer_sleep_ns{0};
static std::mutex g_thread_label_mtx;
static std::unordered_map<uint64_t, std::string> g_thread_labels;

static std::string lookup_thread_label(uint64_t tid) {
    std::lock_guard<std::mutex> lk(g_thread_label_mtx);
    auto it = g_thread_labels.find(tid);
    return (it != g_thread_labels.end()) ? it->second : "";
}

struct ThreadCpuSample {
    uint64_t tid = 0;
    double cpu_sec = 0.0;
    int run_state = 0;
};

static std::vector<ThreadCpuSample> sample_mach_threads() {
    std::vector<ThreadCpuSample> out;
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS || !list) return out;
    out.reserve(count);
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        thread_basic_info_data_t bi{};
        mach_msg_type_number_t bic = THREAD_BASIC_INFO_COUNT;
        if (thread_info(list[i], THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&bi), &bic) == KERN_SUCCESS) {
            thread_identifier_info_data_t idinfo{};
            mach_msg_type_number_t idc = THREAD_IDENTIFIER_INFO_COUNT;
            uint64_t tid = static_cast<uint64_t>(list[i]);
            if (thread_info(list[i], THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&idinfo), &idc) == KERN_SUCCESS) {
                tid = idinfo.thread_id;
            }
            double sec = (bi.user_time.seconds + bi.system_time.seconds) +
                         (bi.user_time.microseconds + bi.system_time.microseconds) * 1e-6;
            out.push_back({tid, sec, bi.run_state});
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), count * sizeof(thread_act_t));
    return out;
}

uint32_t d3d_format_pitch(uint32_t fmt, uint32_t w) {
    uint32_t bw = std::max(1u, (w + 3u) / 4u);
    switch (fmt) {
        case D3DFMT_DXT1: case D3DFMT_ATI1: return bw * 8u;
        case D3DFMT_DXT2: case D3DFMT_DXT3: case D3DFMT_DXT4: case D3DFMT_DXT5:
        case D3DFMT_ATI2: return bw * 16u;
        case D3DFMT_A8: case D3DFMT_L8: return w;
        case D3DFMT_R5G6B5: case D3DFMT_A1R5G5B5: case D3DFMT_X1R5G5B5: case D3DFMT_A4R4G4B4:
        case D3DFMT_A8L8: case D3DFMT_L16: case D3DFMT_V8U8: case D3DFMT_R16F: case D3DFMT_D16:
            return w * 2u;
        case D3DFMT_R8G8B8: return w * 3u;
        case D3DFMT_A16B16G16R16: case D3DFMT_A16B16G16R16F: case D3DFMT_G32R32F:
            return w * 8u;
        case D3DFMT_A32B32G32R32F:
            return w * 16u;
        default: return w * 4u;
    }
}

uint32_t d3d_format_slice_height(uint32_t fmt, uint32_t h) {
    if (is_compressed_format(fmt)) return std::max(1u, (h + 3u) / 4u);
    return std::max(1u, h);
}

// ============================================================================
// Guest COM Object Allocation Helper
// Every guest COM object is an 8-byte struct { uint32_t vtable_va; uint32_t obj_id; }
// ============================================================================

struct ComHeader {
    uint32_t vtable_va;
    uint32_t obj_id;
};

uint32_t alloc_com_obj(uint32_t vtable_va, uint32_t obj_id) {
    uint32_t va = GuestMemory::instance().alloc_com_mem(16u, 16u);
    mem_w32(va + 0, vtable_va);
    mem_w32(va + 4, obj_id);
    return va;
}

uint32_t get_com_id(uint32_t this_va) {
    if (!this_va) return 0;
    return mem_r32(this_va + 4);
}

// ============================================================================
// Compiled Shader Registry & ID3DXBuffer / ID3DXConstantTable
// ============================================================================

static uint16_t compute_max_const_reg(const bp::d3d9::TranspileResult& tr) {
    uint32_t mx = 1u;
    uint32_t limit = tr.is_pixel ? 224u : 256u;
    for (const auto& rc : tr.constants) {
        if (rc.reg_set == bp::d3d9::ConstantRegisterSet::Float4) {
            uint32_t end = rc.reg_index + std::max(1u, rc.reg_count);
            if (end > mx) mx = end;
        }
    }
    return static_cast<uint16_t>(std::min(mx, limit));
}

struct PrewarmedShader {
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
    id<MTLLibrary> lib = nil;
    id<MTLFunction> fn = nil;
};

struct PrewarmShaderRegistry {
    std::mutex mtx;
    std::unordered_map<uint64_t, std::shared_ptr<PrewarmedShader>> map;
    std::atomic<bool> started{false};
};

PrewarmShaderRegistry& g_prewarm_shaders() {
    static PrewarmShaderRegistry* inst = new PrewarmShaderRegistry();
    return *inst;
}

MTLCompileOptions* make_mtl_compile_options(bool is_pixel) {
    MTLCompileOptions* opts = [[MTLCompileOptions alloc] init];
    if (!is_pixel) {
        // Keep bit-exact position invariance + safe math on Vertex Shaders for Z-prepass parity
        if (@available(macOS 11.0, *)) {
            opts.preserveInvariance = YES;
        }
        if (@available(macOS 15.0, *)) {
            opts.mathMode = MTLMathModeSafe;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }
    } else {
        // Fragment shaders run at full Apple GPU fast-math (FMA, fast rcp/rsqrt) for lower power & heat
        if (@available(macOS 15.0, *)) {
            opts.mathMode = MTLMathModeFast;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            opts.fastMathEnabled = YES;
#pragma clang diagnostic pop
        }
    }
    return opts;
}

void start_shader_cache_prewarm(id<MTLDevice> mtl_dev) {
    if (!mtl_dev) return;
    auto& reg = g_prewarm_shaders();
    if (reg.started.exchange(true)) return;
    std::string save_root = VFS::instance().save_root();
    if (save_root.empty()) return;
    std::string cache_dir = save_root + "/Criterion Games/Burnout Paradise/ShaderCache";

    std::thread([mtl_dev, cache_dir]() {
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
        @autoreleasepool {
            std::error_code ec;
            if (!std::filesystem::is_directory(cache_dir, ec)) return;
            // Limit in-flight pre-warm compilations to 4 so Metal's XPC compiler stays
            // immediately responsive for urgent boot UI shaders on frames #3..#15.
            struct PrewarmLimiter {
                std::mutex mtx;
                std::condition_variable cv;
                int in_flight = 0;
            };
            auto limiter = std::make_shared<PrewarmLimiter>();
            uint32_t queued = 0;
            for (const auto& ent : std::filesystem::directory_iterator(cache_dir, ec)) {
                if (!ent.is_regular_file(ec)) continue;
                auto fsz = ent.file_size(ec);
                if (ec || fsz < 40 || fsz > 2u * 1024u * 1024u) continue;
                FILE* fp = std::fopen(ent.path().c_str(), "rb");
                if (!fp) continue;
                std::vector<uint8_t> buf(static_cast<size_t>(fsz));
                size_t got = std::fread(buf.data(), 1, buf.size(), fp);
                std::fclose(fp);
                if (got != buf.size()) continue;

                uint32_t magic = 0, total_sz = 0;
                uint64_t payload_hash = 0;
                std::memcpy(&magic, buf.data() + 0, 4);
                std::memcpy(&total_sz, buf.data() + 12, 4);
                std::memcpy(&payload_hash, buf.data() + 16, 8);
                if (magic != BP_SHADER_MAGIC || total_sz != buf.size()) continue;

                size_t pos = 24;
                auto skip_bytes = [&](size_t n) -> bool {
                    if (pos + n > total_sz) return false;
                    pos += n; return true;
                };
                auto get_u8 = [&](uint8_t& v) -> bool {
                    if (pos + 1 > total_sz) return false;
                    v = buf[pos++]; return true;
                };
                auto get_u32 = [&](uint32_t& v) -> bool {
                    if (pos + 4 > total_sz) return false;
                    std::memcpy(&v, buf.data() + pos, 4); pos += 4; return true;
                };
                auto get_str = [&](std::string& s) -> bool {
                    uint32_t n = 0; if (!get_u32(n) || pos + n > total_sz) return false;
                    s.assign(reinterpret_cast<const char*>(buf.data() + pos), n); pos += n; return true;
                };

                uint8_t b_px = 0, b_dep = 0;
                if (!get_u8(b_px) || !get_u8(b_dep)) continue;
                if (!skip_bytes(12 + 16)) continue; // masks + sampler_kinds[16]
                std::string dbg_lbl, entry_name, msl_src;
                if (!get_str(dbg_lbl) || !get_str(entry_name) || !get_str(msl_src)) continue;
                if (entry_name.empty() || msl_src.empty()) continue;

                std::shared_ptr<PrewarmedShader> pw;
                {
                    auto& r = g_prewarm_shaders();
                    std::lock_guard<std::mutex> lk(r.mtx);
                    if (r.map.count(payload_hash)) continue;
                    pw = std::make_shared<PrewarmedShader>();
                    r.map.emplace(payload_hash, pw);
                }

                {
                    std::unique_lock<std::mutex> llk(limiter->mtx);
                    limiter->cv.wait(llk, [&]() { return limiter->in_flight < 4; });
                    limiter->in_flight++;
                }
                @autoreleasepool {
                    NSString* msl_ns = [NSString stringWithUTF8String:msl_src.c_str()];
                    if (!msl_ns) {
                        {
                            std::lock_guard<std::mutex> plk(pw->mtx);
                            pw->done = true;
                        }
                        pw->cv.notify_all();
                        {
                            std::lock_guard<std::mutex> llk(limiter->mtx);
                            limiter->in_flight--;
                        }
                        limiter->cv.notify_one();
                        continue;
                    }
                    MTLCompileOptions* opts = make_mtl_compile_options(b_px != 0);
                    [mtl_dev newLibraryWithSource:msl_ns options:opts completionHandler:^(id<MTLLibrary> lib, NSError* err) {
                        (void)err;
                        id<MTLFunction> fn = nil;
                        if (lib) {
                            fn = [lib newFunctionWithName:[NSString stringWithUTF8String:entry_name.c_str()]];
                        }
                        {
                            std::lock_guard<std::mutex> plk(pw->mtx);
                            pw->lib = lib;
                            pw->fn = fn;
                            pw->done = true;
                        }
                        pw->cv.notify_all();
                        {
                            std::lock_guard<std::mutex> llk(limiter->mtx);
                            limiter->in_flight--;
                        }
                        limiter->cv.notify_one();
                    }];
                }
                queued++;
            }
            if (queued > 0) {
                std::fprintf(stderr, "[D3D9/Metal] Pre-warmed %u unique cached BPH8 shaders on background compiler threads\n", queued);
            }
        }
    }).detach();
}

struct CompiledShaderObj {
    uint32_t obj_id = 0;
    bool is_pixel = false;
    uint16_t max_const_reg = 1;
    std::string debug_label;
    bp::d3d9::TranspileResult tr;
    id<MTLLibrary> mtl_lib = nil;
    id<MTLFunction> mtl_fn = nil;
    std::shared_ptr<PrewarmedShader> prewarm_ref;
    std::mutex compile_mtx;
    std::condition_variable compile_cv;
    bool compile_done = false;
    uint32_t guest_blob_va = 0; // Self-contained BPH2 blob for ShaderCache persistence
    uint32_t guest_blob_size = 0;
    uint32_t const_table_va = 0;
    std::vector<uint32_t> const_name_vas; // Guest strings for D3DXCONSTANT_DESC::Name

    id<MTLFunction> wait_mtl_fn() {
        std::shared_ptr<PrewarmedShader> pw;
        {
            std::unique_lock<std::mutex> lk(compile_mtx);
            if (compile_done) return mtl_fn;
            pw = prewarm_ref;
        }
        if (pw) {
            id<MTLLibrary> lib = nil;
            id<MTLFunction> fn = nil;
            {
                std::unique_lock<std::mutex> plk(pw->mtx);
                pw->cv.wait(plk, [&]() { return pw->done; });
                lib = pw->lib;
                fn = pw->fn;
            }
            std::lock_guard<std::mutex> lk(compile_mtx);
            mtl_lib = lib;
            mtl_fn = fn;
            prewarm_ref.reset();
            compile_done = true;
            compile_cv.notify_all();
            return mtl_fn;
        }
        std::unique_lock<std::mutex> lk(compile_mtx);
        compile_cv.wait(lk, [&]() { return compile_done; });
        return mtl_fn;
    }
};

struct D3DXBufferObj {
    uint32_t ref_count = 1;
    uint32_t data_va = 0;
    uint32_t size = 0;
    uint32_t shader_id = 0;
};

struct D3DVertexElement {
    uint16_t stream;
    uint16_t offset;
    uint8_t type;
    uint8_t method;
    uint8_t usage;
    uint8_t usage_index;
};

struct VertexDeclObj {
    uint32_t id = 0;
    uint32_t ref_count = 1;
    std::vector<D3DVertexElement> elems;
};

struct BufferObj {
    uint32_t obj_id = 0;
    uint32_t ref_count = 1;
    bool is_index = false;
    uint32_t length = 0;
    uint32_t usage = 0;
    uint32_t fvf_or_fmt = 0;
    uint32_t pool = 0;
    uint32_t guest_va = 0;
    id<MTLBuffer> mtl_buf = nil;
    bool dynamic_bound = false;
    std::mutex pool_mtx;
    std::vector<id<MTLBuffer>> free_mtl_bufs;
    uint32_t lock_offset = 0;
    uint32_t lock_size = 0;
    uint32_t lock_flags = 0;

    ~BufferObj() {
        if (guest_va) {
            GuestMemory::instance().heap_free(guest_va);
            guest_va = 0;
        }
    }
};

struct TextureObj {
    uint32_t obj_id = 0;
    uint32_t ref_count = 1;
    uint32_t kind = 0; // 0=2D, 1=Cube, 2=Volume, 3=StandaloneSurface
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t depth = 1;
    uint32_t levels = 1;
    uint32_t usage = 0;
    uint32_t d3d_fmt = D3DFMT_A8R8G8B8;
    uint32_t pool = 0;
    uint8_t sample_count = 1;
    bool is_null_rt = false;
    bool is_depth = false;
    bool needs_swizzle_view = false; // True when RT texture needs deferred D3D swizzle on sampling
    std::atomic<bool> bound_in_flight{false};
    std::atomic<uint32_t> uploaded_mip_mask{0u};
    id<MTLTexture> mtl_tex = nil;
    id<MTLTexture> srgb_view = nil;        // Lazy sRGB view for D3DRS_SRGBWRITEENABLE / linear-swizzle sampling
    id<MTLTexture> sample_view = nil;      // Lazy swizzled view for RT/INTZ sampling
    id<MTLTexture> srgb_sample_view = nil; // Lazy sRGB + swizzled view for D3DSAMP_SRGBTEXTURE
    // Per-(slice, level) guest staging memory for LockRect/UnlockRect
    struct LockStaging {
        uint32_t guest_va = 0;
        uint32_t pitch = 0;
        uint32_t slice_pitch = 0;
        uint32_t size = 0;
        bool locked = false;
        bool read_only = false;
        bool from_rt_readback = false;
        bool has_rect = false;
        uint32_t rx = 0, ry = 0, rw = 0, rh = 0;
    };
    std::mutex staging_mtx;
    std::unordered_map<uint32_t, LockStaging> staging; // key = (slice << 8) | level
    std::unordered_map<uint32_t, uint32_t> surf_vas;   // key = (slice << 8) | level -> guest IDirect3DSurface9*

    ~TextureObj() {
        for (auto& kv : staging) {
            if (kv.second.guest_va) {
                GuestMemory::instance().heap_free(kv.second.guest_va);
                kv.second.guest_va = 0;
            }
        }
    }
};

struct SurfaceObj {
    uint32_t id = 0;
    uint32_t ref_count = 1;
    uint32_t tex_id = 0;
    uint32_t slice = 0;
    uint32_t level = 0;
    uint32_t width = 1;
    uint32_t height = 1;
    uint32_t d3d_fmt = D3DFMT_A8R8G8B8;
    uint8_t sample_count = 1;
};

struct ShaderHandleObj {
    uint32_t id = 0;
    uint32_t ref_count = 1;
    uint32_t compiled_id = 0;
    bool is_pixel = false;
};

struct QueryObj {
    uint32_t id = 0;
    uint32_t ref_count = 1;
    uint32_t type = 0;
};

// ============================================================================
// Pipeline / DepthStencil / Sampler Cache Keys
// ============================================================================

struct PSOKey {
    uint32_t vs_id = 0;
    uint32_t ps_id = 0;
    uint32_t vdecl_id = 0;
    uint32_t fvf = 0;
    uint16_t rt_fmt[4] = {};
    uint16_t ds_fmt = 0;
    uint8_t blend_en = 0;
    uint8_t src_blend = 2;
    uint8_t dst_blend = 1;
    uint8_t blend_op = 1;
    uint8_t sep_alpha = 0;
    uint8_t src_alpha = 2;
    uint8_t dst_alpha = 1;
    uint8_t alpha_op = 1;
    uint8_t write_mask[4] = {0xF, 0xF, 0xF, 0xF};
    uint8_t instanced_mask = 0;
    uint8_t sample_count = 1;
    uint32_t strides[4] = {};
    uint32_t step_rates[4] = {};

    bool operator==(const PSOKey& o) const {
        return std::memcmp(this, &o, sizeof(PSOKey)) == 0;
    }
};

struct PSOKeyHash {
    size_t operator()(const PSOKey& k) const {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&k);
        size_t h = 1469598103934665603ULL;
        for (size_t i = 0; i < sizeof(PSOKey); ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return h;
    }
};

struct DepthKey {
    uint8_t z_en = 1;
    uint8_t z_write = 1;
    uint8_t z_func = 4; // LESSEQUAL
    uint8_t st_en = 0;
    uint8_t st_func = 8;
    uint8_t st_fail = 1;
    uint8_t st_zfail = 1;
    uint8_t st_pass = 1;
    uint8_t st_rmask = 0xFF;
    uint8_t st_wmask = 0xFF;
    uint8_t two_sided = 0;
    uint8_t ccw_func = 8;
    uint8_t ccw_fail = 1;
    uint8_t ccw_zfail = 1;
    uint8_t ccw_pass = 1;

    bool operator==(const DepthKey& o) const {
        return std::memcmp(this, &o, sizeof(DepthKey)) == 0;
    }
};

struct DepthKeyHash {
    size_t operator()(const DepthKey& k) const {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&k);
        size_t h = 1469598103934665603ULL;
        for (size_t i = 0; i < sizeof(DepthKey); ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return h;
    }
};

struct SamplerKey {
    uint8_t addr_u = 1;
    uint8_t addr_v = 1;
    uint8_t addr_w = 1;
    uint8_t min_f = 2;
    uint8_t mag_f = 2;
    uint8_t mip_f = 2;
    uint8_t aniso = 1;
    uint8_t border_mode = 0; // 0=TransparentBlack, 1=OpaqueBlack, 2=OpaqueWhite
    uint8_t max_mip = 0;
    uint8_t force_nearest = 0;

    bool operator==(const SamplerKey& o) const {
        return std::memcmp(this, &o, sizeof(SamplerKey)) == 0;
    }
};

struct ClearPSOKey {
    uint16_t rt_fmt[4] = {};
    uint16_t ds_fmt = 0;
    uint8_t clear_color = 0;
    uint8_t sample_count = 1;

    bool operator==(const ClearPSOKey& o) const {
        return std::memcmp(this, &o, sizeof(ClearPSOKey)) == 0;
    }
};

struct ClearPSOKeyHash {
    size_t operator()(const ClearPSOKey& k) const {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&k);
        size_t h = 2166136261u;
        for (size_t i = 0; i < sizeof(ClearPSOKey); ++i) { h ^= p[i]; h *= 16777619u; }
        return h;
    }
};

struct SamplerKeyHash {
    size_t operator()(const SamplerKey& k) const {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&k);
        size_t h = 2166136261u;
        for (size_t i = 0; i < sizeof(SamplerKey); ++i) {
            h ^= p[i];
            h *= 16777619u;
        }
        return h;
    }
};

// ============================================================================
// Global Metal Renderer State
// ============================================================================

struct MetalD3D9 {
    std::mutex mtx;

    // Vtables (guest VAs)
    uint32_t vt_d3d9 = 0;
    uint32_t vt_device = 0;
    uint32_t vt_tex2d = 0;
    uint32_t vt_texcube = 0;
    uint32_t vt_texvol = 0;
    uint32_t vt_surface = 0;
    uint32_t vt_vb = 0;
    uint32_t vt_ib = 0;
    uint32_t vt_vdecl = 0;
    uint32_t vt_vs = 0;
    uint32_t vt_ps = 0;
    uint32_t vt_query = 0;
    uint32_t vt_d3dxbuf = 0;
    uint32_t vt_ctable = 0;

    // Singleton COM instances
    uint32_t d3d9_va = 0;
    uint32_t device_va = 0;

    // Metal core objects
    std::mutex metal_init_mtx;
    std::atomic<bool> metal_initialized{false};
    id<MTLDevice> dev = nil;
    id<MTLCommandQueue> queue = nil;
    id binary_archive_obj = nil; // id<MTLBinaryArchive> on macOS 11+
    std::string binary_archive_path;
    std::mutex archive_mtx;
    std::atomic<bool> archive_dirty{false};
    std::atomic<bool> archive_saving{false};
    std::atomic<uint64_t> archive_last_add_ns{0};
    std::atomic<uint32_t> archive_hits{0};
    std::atomic<uint32_t> archive_misses{0};
    SDL_MetalView sdl_metal_view = nullptr;
    CAMetalLayer* metal_layer = nil;
    uint32_t focus_hwnd = 0;

    // Built-in helper pipelines & dummy textures
    id<MTLLibrary> builtin_lib = nil;
    id<MTLFunction> blit_vs = nil;
    id<MTLFunction> blit_ps = nil;
    id<MTLFunction> present_gamma_ps = nil;
    id<MTLFunction> resolve_msaa_ps = nil;
    id<MTLFunction> resolve_msaa_point_ps = nil;
    id<MTLFunction> resolve_depth_msaa_ps = nil;
    id<MTLFunction> present_gamma_msaa_ps = nil;
    id<MTLFunction> clear_vs = nil;
    id<MTLFunction> clear_ps = nil;
    id<MTLFunction> fallback_vs = nil;
    id<MTLFunction> fallback_ps = nil;
    id<MTLTexture> dummy_tex2d = nil;
    id<MTLTexture> dummy_texcube = nil;
    id<MTLTexture> dummy_tex3d = nil;
    id<MTLTexture> gamma_lut_tex = nil;
    bool supports_float32_filtering = false;
    uint16_t gamma_ramp[3][256] = {};
    bool gamma_ramp_custom = false;
    id<MTLSamplerState> linear_sampler = nil;
    id<MTLSamplerState> point_sampler = nil;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> blit_psos;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> present_gamma_psos;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> msaa_resolve_psos;
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> colorfill_psos;
    std::unordered_map<ClearPSOKey, id<MTLRenderPipelineState>, ClearPSOKeyHash> clear_psos;
    std::unordered_map<uint8_t, id<MTLDepthStencilState>> clear_depth_states;

    // Backbuffer & default depth-stencil
    uint32_t bb_width = 1280;
    uint32_t bb_height = 720;
    uint32_t bb_fmt = D3DFMT_A8R8G8B8;
    uint8_t bb_sample_count = 1;
    uint32_t bb_tex_id = 0;
    uint32_t bb_surf_id = 0;
    uint32_t bb_surf_va = 0;
    uint32_t ds_tex_id = 0;
    uint32_t ds_surf_id = 0;
    uint32_t ds_surf_va = 0;

    // Frame command buffer & lazy render pass encoder
    id<MTLCommandBuffer> cmd_buf = nil;
    id<MTLRenderCommandEncoder> enc = nil;
    bool pass_active = false;
    bool pending_clear_color = false;
    bool pending_clear_depth = false;
    bool pending_clear_stencil = false;
    MTLClearColor clear_color = MTLClearColorMake(0, 0, 0, 1);
    double clear_depth = 1.0;
    uint32_t clear_stencil = 0;
    uint64_t frame_count = 0;
    uint64_t draw_count = 0;

    // Per-pass Metal encoder state shadow & dirty-tracking (avoids redundant Metal calls & constant copies)
    struct PsState {
        uint32_t alpha_func = 0;
        float alpha_ref = 0.0f;
        uint32_t shadow_mask = 0;
        uint32_t point_sprite = 0;
        float lod_bias[16] = {};
    };
    bool pso_dirty = true;
    id<MTLRenderPipelineState> cached_pso = nil;
    uint32_t cached_pso_up_stride = 0xFFFFFFFFu;
    uint8_t cached_pso_inst_mask = 0xFFu;
    bool ds_dirty = true;
    id<MTLDepthStencilState> cached_ds = nil;
    uint16_t smp_dirty_mask = 0xFFFFu;
    id<MTLSamplerState> cached_smp[16][2] = {};

    __unsafe_unretained id<MTLRenderPipelineState> enc_pso = nil;
    __unsafe_unretained id<MTLDepthStencilState> enc_ds = nil;
    uint32_t enc_stencil_ref = 0xFFFFFFFFu;
    uint32_t enc_blend_factor = 0;
    bool enc_blend_factor_valid = false;
    float enc_depth_bias = 0.0f;
    float enc_slope_bias = 0.0f;
    bool enc_bias_valid = false;
    uint32_t enc_fill_mode = 0xFFFFFFFFu;
    uint32_t enc_cull_mode = 0xFFFFFFFFu;
    bool enc_winding_set = false;
    MTLScissorRect enc_scissor = {0, 0, 0, 0};
    bool enc_scissor_valid = false;
    float enc_point_size = -1.0f;
    float enc_half_pix_x = 0.0f;
    float enc_half_pix_y = 0.0f;
    PsState enc_ps_state{};
    bool enc_ps_state_valid = false;
    bool ps_state_dirty = true;
    bool vs_const_dirty = true;
    bool ps_const_dirty = true;
    uint16_t enc_vs_const_regs = 0;
    uint16_t enc_ps_const_regs = 0;
    __unsafe_unretained id<MTLBuffer> enc_vs_const_buf = nil;
    __unsafe_unretained id<MTLBuffer> enc_ps_const_buf = nil;
    __unsafe_unretained id<MTLTexture> enc_ps_tex[16] = {};
    __unsafe_unretained id<MTLSamplerState> enc_ps_smp[16] = {};
    __unsafe_unretained id<MTLBuffer> enc_vb[4] = {};
    uint32_t enc_vb_off[4] = {};
    bool cur_ds_is_d16 = false;

    // Direct cached shared_ptr handles for zero-map-lookup draw loop
    std::shared_ptr<CompiledShaderObj> cur_vs_obj;
    std::shared_ptr<CompiledShaderObj> cur_ps_obj;
    std::shared_ptr<VertexDeclObj> cur_vdecl_obj;
    std::shared_ptr<BufferObj> cur_ib_obj;
    std::shared_ptr<BufferObj> cur_vb_obj[4];
    std::shared_ptr<TextureObj> cur_tex_obj[16];
    std::vector<uint32_t> scratch_fan_idx;

    // Real-time Mach per-thread CPU & frame-time breakdown profiler (BP_PERF=1 or Cmd+Shift+P)
    bool perf_enabled = false;
    bool perf_dump_active = false;
    uint64_t perf_win_start_ns = 0;
    uint64_t perf_last_frame_ns = 0;
    double perf_win_cpu_sec = 0.0;
    uint64_t perf_win_frames = 0;
    uint64_t perf_win_draws = 0;
    uint64_t perf_win_const_bytes = 0;
    uint64_t perf_win_const_uploads = 0;
    uint64_t perf_win_const_skips = 0;
    uint64_t perf_win_pso_binds = 0;
    uint64_t perf_win_ds_binds = 0;
    uint64_t perf_win_tex_binds = 0;
    uint64_t perf_win_encode_ns = 0;
    uint64_t perf_win_present_wait_ns = 0;
    uint64_t perf_win_pacer_sleep_ns = 0;
    std::vector<double> perf_frame_ms;
    std::unordered_map<uint64_t, double> perf_thread_start_cpu;
    mach_timebase_info_data_t perf_tb{};
    uint64_t perf_cntfrq = 0;
    std::atomic<bool> perf_sampler_stop{false};
    std::thread perf_sampler_thread;
    std::vector<std::pair<uint64_t, uint64_t>> perf_pc_samples;

    uint64_t perf_now_ns() const {
#if defined(__aarch64__)
        uint64_t ticks = 0;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(ticks));
        uint64_t freq = perf_cntfrq;
        if (freq == 0) {
            __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        }
        if (freq == 1000000000ULL) return ticks;
        if (freq == 24000000ULL) return (ticks * 125ULL) / 3ULL;
        return freq ? static_cast<uint64_t>((static_cast<__uint128_t>(ticks) * 1000000000ULL) / freq) : ticks;
#else
        uint64_t ticks = mach_absolute_time();
        return (perf_tb.denom != 0) ? ((ticks * perf_tb.numer) / perf_tb.denom) : ticks;
#endif
    }

    static std::string resolve_pc_symbol(uint64_t pc) {
        Dl_info dli{};
        if (dladdr(reinterpret_cast<const void*>(pc), &dli) && dli.dli_sname) {
            return std::string(dli.dli_sname);
        }
        char hex[64];
        if (dli.dli_fname) {
            const char* slash = std::strrchr(dli.dli_fname, '/');
            const char* base = slash ? slash + 1 : dli.dli_fname;
            uint64_t off = dli.dli_fbase ? (pc - reinterpret_cast<uintptr_t>(dli.dli_fbase)) : pc;
            std::snprintf(hex, sizeof(hex), "%s+0x%llx", base, static_cast<unsigned long long>(off));
        } else {
            std::snprintf(hex, sizeof(hex), "0x%llx", static_cast<unsigned long long>(pc));
        }
        return std::string(hex);
    }

    void perf_stop_sampler() {
        perf_sampler_stop.store(true, std::memory_order_release);
        if (perf_sampler_thread.joinable()) {
            perf_sampler_thread.join();
        }
    }

    void perf_start_window(bool enable_pc_sampler = false) {
        perf_stop_sampler();
        if (perf_tb.denom == 0) mach_timebase_info(&perf_tb);
#if defined(__aarch64__)
        if (perf_cntfrq == 0) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(perf_cntfrq));
#endif
        perf_win_start_ns = perf_now_ns();
        perf_last_frame_ns = perf_win_start_ns;
        struct rusage ru{};
        getrusage(RUSAGE_SELF, &ru);
        perf_win_cpu_sec = (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                           (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1e-6;
        perf_win_frames = 0;
        perf_win_draws = 0;
        perf_win_const_bytes = 0;
        perf_win_const_uploads = 0;
        perf_win_const_skips = 0;
        perf_win_pso_binds = 0;
        perf_win_ds_binds = 0;
        perf_win_tex_binds = 0;
        perf_win_encode_ns = 0;
        perf_win_present_wait_ns = 0;
        perf_win_pacer_sleep_ns = 0;
        g_pacer_sleep_ns.exchange(0, std::memory_order_relaxed);
        perf_frame_ms.clear();
        perf_frame_ms.reserve(128);
        perf_thread_start_cpu.clear();
        for (const auto& ts : sample_mach_threads()) {
            perf_thread_start_cpu[ts.tid] = ts.cpu_sec;
        }
        perf_pc_samples.clear();
        if (enable_pc_sampler) {
            perf_pc_samples.reserve(16384);
            perf_sampler_stop.store(false, std::memory_order_release);
            perf_sampler_thread = std::thread([this]() {
                pthread_setname_np("BP_PerfSampler");
                register_current_thread_label("BP_PerfSampler");
                mach_port_t self_task = mach_task_self();
                thread_t self_thr = mach_thread_self();
                while (!perf_sampler_stop.load(std::memory_order_acquire)) {
                    usleep(2000); // 500 Hz ON-CPU PC sampler during 2s capture window only
                    if (perf_sampler_stop.load(std::memory_order_acquire)) break;
                    thread_act_array_t threads = nullptr;
                    mach_msg_type_number_t count = 0;
                    if (task_threads(self_task, &threads, &count) != KERN_SUCCESS || !threads) continue;
                    for (mach_msg_type_number_t i = 0; i < count; ++i) {
                        if (threads[i] != self_thr) {
                            thread_basic_info_data_t bi{};
                            mach_msg_type_number_t bsz = THREAD_BASIC_INFO_COUNT;
                            if (thread_info(threads[i], THREAD_BASIC_INFO,
                                            reinterpret_cast<thread_info_t>(&bi), &bsz) == KERN_SUCCESS &&
                                bi.run_state == TH_STATE_RUNNING) {
                                thread_identifier_info_data_t ii{};
                                mach_msg_type_number_t isz = THREAD_IDENTIFIER_INFO_COUNT;
                                uint64_t tid = 0;
                                if (thread_info(threads[i], THREAD_IDENTIFIER_INFO,
                                                reinterpret_cast<thread_info_t>(&ii), &isz) == KERN_SUCCESS) {
                                    tid = ii.thread_id;
                                }
                                if (tid && thread_suspend(threads[i]) == KERN_SUCCESS) {
                                    arm_thread_state64_t st{};
                                    mach_msg_type_number_t ssz = ARM_THREAD_STATE64_COUNT;
                                    uint64_t pc = 0;
                                    if (thread_get_state(threads[i], ARM_THREAD_STATE64,
                                                         reinterpret_cast<thread_state_t>(&st), &ssz) == KERN_SUCCESS) {
                                        pc = static_cast<uint64_t>(arm_thread_state64_get_pc(st));
                                    }
                                    thread_resume(threads[i]);
                                    if (pc && perf_pc_samples.size() < 16384) {
                                        perf_pc_samples.push_back({tid, pc});
                                    }
                                }
                            }
                        }
                        mach_port_deallocate(self_task, threads[i]);
                    }
                    vm_deallocate(self_task, reinterpret_cast<vm_address_t>(threads),
                                  count * sizeof(thread_t));
                }
                mach_port_deallocate(self_task, self_thr);
            });
        }
    }

    void perf_finish_window(bool save_file) {
        perf_stop_sampler();
        uint64_t now_ns = perf_now_ns();
        double dt = static_cast<double>(now_ns - perf_win_start_ns) * 1e-9;
        if (dt <= 0.0 || perf_win_frames == 0) return;
        struct rusage ru{};
        getrusage(RUSAGE_SELF, &ru);
        double now_cpu = (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) +
                         (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1e-6;
        double total_cpu_pct = ((now_cpu - perf_win_cpu_sec) / dt) * 100.0;
        double fps = static_cast<double>(perf_win_frames) / dt;
        double inv_f = 1.0 / static_cast<double>(perf_win_frames);
        double avg_ms = (dt * 1000.0) * inv_f;

        double p50 = avg_ms, p95 = avg_ms, p99 = avg_ms, max_ms = avg_ms;
        if (!perf_frame_ms.empty()) {
            std::vector<double> sorted = perf_frame_ms;
            std::sort(sorted.begin(), sorted.end());
            auto pct = [&](double p) {
                size_t idx = std::min(sorted.size() - 1, static_cast<size_t>(p * static_cast<double>(sorted.size() - 1)));
                return sorted[idx];
            };
            p50 = pct(0.50);
            p95 = pct(0.95);
            p99 = pct(0.99);
            max_ms = sorted.back();
        }
        double enc_ms = (perf_win_encode_ns * inv_f) * 1e-6;
        double wait_ms = (perf_win_present_wait_ns * inv_f) * 1e-6;
        double pacer_ms = (perf_win_pacer_sleep_ns * inv_f) * 1e-6;
        double game_ms = std::max(0.0, avg_ms - enc_ms - wait_ms - pacer_ms);

        // Per-thread Mach CPU% breakdown
        auto end_threads = sample_mach_threads();
        std::vector<std::pair<double, uint64_t>> thread_pcts;
        for (const auto& ts : end_threads) {
            double start_s = perf_thread_start_cpu.count(ts.tid) ? perf_thread_start_cpu[ts.tid] : 0.0;
            double d_cpu = std::max(0.0, ts.cpu_sec - start_s);
            double pct = (d_cpu / dt) * 100.0;
            if (pct >= 0.2) thread_pcts.push_back({pct, ts.tid});
        }
        std::sort(thread_pcts.begin(), thread_pcts.end(),
                  [](const auto& a, const auto& b) { return a.first > b.first; });

        std::string report;
        char buf[1024];
        std::snprintf(buf, sizeof(buf),
                      "=== Burnout Paradise Live Performance Report (frame #%llu, %llu frames over %.2fs, %ux%u) ===\n"
                      "  Frame Pacing:  FPS=%.2f | avg=%.2fms | p50=%.2fms | p95=%.2fms | p99=%.2fms | max=%.2fms\n"
                      "  Frame Budget:  game_cpu=%.2fms | d3d9_metal_encode=%.2fms | present_gpu_wait=%.2fms | pacer_0pct_sleep=%.2fms\n"
                      "  Total CPU:     %.1f%% across %zu Mach threads (%zu active >=0.2%%)\n"
                      "  Metal Stats:   draws=%.0f/f | const=%.1f KB/f (up=%llu skip=%llu) | pso=%.0f/f | ds=%.0f/f | tex=%.0f/f\n",
                      static_cast<unsigned long long>(frame_count),
                      static_cast<unsigned long long>(perf_win_frames), dt, bb_width, bb_height,
                      fps, avg_ms, p50, p95, p99, max_ms,
                      game_ms, enc_ms, wait_ms, pacer_ms,
                      total_cpu_pct, end_threads.size(), thread_pcts.size(),
                      perf_win_draws * inv_f,
                      (perf_win_const_bytes * inv_f) / 1024.0,
                      static_cast<unsigned long long>(perf_win_const_uploads / perf_win_frames),
                      static_cast<unsigned long long>(perf_win_const_skips / perf_win_frames),
                      perf_win_pso_binds * inv_f,
                      perf_win_ds_binds * inv_f,
                      perf_win_tex_binds * inv_f);
        report += buf;
        report += "  Per-Thread CPU% (Mach THREAD_BASIC_INFO):\n";
        for (size_t i = 0; i < std::min<size_t>(thread_pcts.size(), 14); ++i) {
            std::string lbl = lookup_thread_label(thread_pcts[i].second);
            std::snprintf(buf, sizeof(buf), "    thread 0x%llx%s%s%s: %.1f%%%s\n",
                          static_cast<unsigned long long>(thread_pcts[i].second),
                          lbl.empty() ? "" : " (", lbl.c_str(), lbl.empty() ? "" : ")",
                          thread_pcts[i].first,
                          (thread_pcts[i].first > 80.0) ? "  [WARNING: HIGH CPU / POSSIBLE SPIN]" : "");
            report += buf;
        }
        if (!perf_pc_samples.empty()) {
            // Resolve unique PCs once via dladdr (all threads running, safe!)
            std::unordered_map<uint64_t, std::string> pc_to_sym;
            for (const auto& sp : perf_pc_samples) {
                if (!pc_to_sym.count(sp.second)) pc_to_sym[sp.second] = resolve_pc_symbol(sp.second);
            }
            std::unordered_map<std::string, uint32_t> global_counts;
            std::unordered_map<uint64_t, std::unordered_map<std::string, uint32_t>> per_tid_counts;
            std::unordered_map<uint64_t, uint32_t> per_tid_total;
            for (const auto& sp : perf_pc_samples) {
                const std::string& sym = pc_to_sym[sp.second];
                global_counts[sym]++;
                per_tid_counts[sp.first][sym]++;
                per_tid_total[sp.first]++;
            }
            std::vector<std::pair<uint32_t, std::string>> gtop;
            gtop.reserve(global_counts.size());
            for (const auto& kv : global_counts) gtop.push_back({kv.second, kv.first});
            std::sort(gtop.begin(), gtop.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            std::snprintf(buf, sizeof(buf), "  ON-CPU PC Hotspots (%zu samples @ 500Hz):\n", perf_pc_samples.size());
            report += buf;
            for (size_t i = 0; i < std::min<size_t>(gtop.size(), 15); ++i) {
                double p = (100.0 * gtop[i].first) / static_cast<double>(perf_pc_samples.size());
                std::snprintf(buf, sizeof(buf), "    %5.1f%% (%4u) %s\n", p, gtop[i].first, gtop[i].second.c_str());
                report += buf;
            }
            report += "  Per-Thread Top ON-CPU Functions:\n";
            for (size_t ti = 0; ti < std::min<size_t>(thread_pcts.size(), 6); ++ti) {
                uint64_t tid = thread_pcts[ti].second;
                auto it = per_tid_counts.find(tid);
                if (it == per_tid_counts.end() || per_tid_total[tid] == 0) continue;
                std::string lbl = lookup_thread_label(tid);
                std::snprintf(buf, sizeof(buf), "    [0x%llx %s | %.1f%% CPU | %u samples]:\n",
                              static_cast<unsigned long long>(tid), lbl.c_str(),
                              thread_pcts[ti].first, per_tid_total[tid]);
                report += buf;
                std::vector<std::pair<uint32_t, std::string>> ttop;
                for (const auto& kv : it->second) ttop.push_back({kv.second, kv.first});
                std::sort(ttop.begin(), ttop.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                for (size_t j = 0; j < std::min<size_t>(ttop.size(), 5); ++j) {
                    double p = (100.0 * ttop[j].first) / static_cast<double>(per_tid_total[tid]);
                    std::snprintf(buf, sizeof(buf), "      %5.1f%% (%3u) %s\n", p, ttop[j].first, ttop[j].second.c_str());
                    report += buf;
                }
            }
            perf_pc_samples.clear();
        }
        std::fprintf(stderr, "%s", report.c_str());

        if (save_file) {
            std::string base = VFS::instance().save_root();
            if (base.empty()) base = "/tmp/BurnoutParadise";
            std::string dir = base + "/FrameDumps";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            std::string path = dir + "/perf_frame_" + std::to_string(frame_count) + ".txt";
            FILE* fp = std::fopen(path.c_str(), "w");
            if (fp) {
                std::fwrite(report.data(), 1, report.size(), fp);
                std::fclose(fp);
                std::fprintf(stderr, "[PERF] Saved live performance report -> %s\n", path.c_str());
            }
        }
    }

    void reset_encoder_state() {
        enc_pso = nil;
        enc_ds = nil;
        enc_stencil_ref = 0xFFFFFFFFu;
        enc_blend_factor_valid = false;
        enc_bias_valid = false;
        enc_fill_mode = 0xFFFFFFFFu;
        enc_cull_mode = 0xFFFFFFFFu;
        enc_winding_set = false;
        enc_scissor_valid = false;
        enc_point_size = -1.0f;
        enc_half_pix_x = 0.0f;
        enc_half_pix_y = 0.0f;
        enc_ps_state_valid = false;
        ps_state_dirty = true;
        vs_const_dirty = true;
        ps_const_dirty = true;
        enc_vs_const_regs = 0;
        enc_ps_const_regs = 0;
        enc_vs_const_buf = nil;
        enc_ps_const_buf = nil;
        for (int i = 0; i < 16; ++i) {
            enc_ps_tex[i] = nil;
            enc_ps_smp[i] = nil;
        }
        for (int i = 0; i < 4; ++i) {
            enc_vb[i] = nil;
            enc_vb_off[i] = 0;
        }
    }

    // Live Frame & Render-Pass Inspector (Cmd+Shift+D or BP_INSPECT_FRAME=<N>)
    bool inspect_active = false;
    uint64_t inspect_frame_num = 0;
    std::string inspect_dir;
    FILE* inspect_fp = nullptr;
    uint32_t inspect_draw_idx = 0;
    uint32_t inspect_pass_idx = 0;
    uint32_t inspect_draws_in_pass = 0;
    std::map<std::string, std::pair<uint32_t, std::string>> inspect_anomalies;

    // Ring buffer for transient UP / fan-index / dynamic uploads (64 MiB x 3 shared ring)
    static constexpr uint32_t RING_SIZE = 64u * 1024u * 1024u;
    id<MTLBuffer> ring_buf[3] = {nil, nil, nil};
    uint8_t* ring_ptr[3] = {nullptr, nullptr, nullptr};
    uint32_t ring_frame = 0;
    uint32_t ring_off = 0;
    dispatch_semaphore_t frame_sema = nullptr;
    bool frame_sema_acquired = false;
    bool active_pass_has_ds = false;
    uint8_t active_sample_count = 1;
    uint8_t active_rt_mask = 0;
    uint32_t active_rt_w = 1280;
    uint32_t active_rt_h = 720;
    float active_vp_w = 1280.0f;
    float active_vp_h = 720.0f;
    std::vector<std::pair<std::shared_ptr<BufferObj>, id<MTLBuffer>>> retired_bufs;
    std::vector<std::shared_ptr<BufferObj>> retired_buf_objs;
    std::vector<std::shared_ptr<TextureObj>> retired_tex_objs;
    std::vector<id<MTLBuffer>> retired_overflow_bufs;

    // Object registries
    uint32_t session_nonce = arc4random();
    uint32_t next_id = 1;
    std::unordered_map<uint32_t, std::shared_ptr<CompiledShaderObj>> compiled_shaders;
    std::unordered_map<std::string, uint32_t> shader_source_cache;
    std::unordered_map<uint64_t, uint32_t> shader_blob_cache;
    std::unordered_map<uint32_t, std::shared_ptr<D3DXBufferObj>> d3dx_bufs;
    std::unordered_map<uint32_t, std::shared_ptr<TextureObj>> textures;
    std::unordered_map<uint32_t, std::shared_ptr<SurfaceObj>> surfaces;
    std::unordered_map<uint32_t, std::shared_ptr<BufferObj>> buffers;
    std::unordered_map<uint32_t, std::shared_ptr<VertexDeclObj>> vdecls;
    std::unordered_map<uint32_t, std::shared_ptr<ShaderHandleObj>> shader_handles;
    std::unordered_map<uint32_t, std::shared_ptr<QueryObj>> queries;

    // Pipeline / Depth / Sampler caches
    std::unordered_map<PSOKey, id<MTLRenderPipelineState>, PSOKeyHash> pso_cache;
    std::unordered_map<DepthKey, id<MTLDepthStencilState>, DepthKeyHash> depth_cache;
    std::unordered_map<SamplerKey, id<MTLSamplerState>, SamplerKeyHash> sampler_cache;

    // Current D3D9 Device State
    uint32_t cur_rt_va[4] = {};
    uint32_t cur_ds_va = 0;
    uint32_t cur_vs_va = 0;
    uint32_t cur_ps_va = 0;
    uint32_t cur_vdecl_va = 0;
    uint32_t cur_fvf = 0;
    uint32_t cur_ib_va = 0;
    struct StreamSlot {
        uint32_t vb_va = 0;
        uint32_t offset = 0;
        uint32_t stride = 0;
        uint32_t freq = 1;
    };
    StreamSlot streams[8] = {};
    uint32_t cur_tex_va[16] = {};
    uint32_t rs[256] = {};
    uint32_t ss[16][16] = {};
    float vs_const_f[256 * 4] = {};
    float ps_const_f[224 * 4] = {};
    int32_t vs_const_i[16 * 4] = {};
    int32_t ps_const_i[16 * 4] = {};
    uint32_t vs_const_b[16] = {};
    uint32_t ps_const_b[16] = {};
    struct Viewport { uint32_t x, y, w, h; float minz, maxz; } vp = {0, 0, 1280, 720, 0.0f, 1.0f};
    struct Rect { int32_t l, t, r, b; } scissor = {0, 0, 1280, 720};

    void init_default_render_states() {
        std::memset(rs, 0, sizeof(rs));
        rs[7]   = 1;          // ZENABLE = TRUE
        rs[14]  = 1;          // ZWRITEENABLE = TRUE
        rs[23]  = 4;          // ZFUNC = LESSEQUAL
        rs[15]  = 0;          // ALPHATESTENABLE = FALSE
        rs[24]  = 0;          // ALPHAREF = 0
        rs[25]  = 8;          // ALPHAFUNC = ALWAYS
        rs[22]  = 3;          // CULLMODE = CCW
        rs[27]  = 0;          // ALPHABLENDENABLE = FALSE
        rs[19]  = 2;          // SRCBLEND = ONE
        rs[20]  = 1;          // DESTBLEND = ZERO
        rs[171] = 1;          // BLENDOP = ADD
        rs[206] = 0;          // SEPARATEALPHABLENDENABLE = FALSE
        rs[207] = 2;          // SRCBLENDALPHA = ONE
        rs[208] = 1;          // DESTBLENDALPHA = ZERO
        rs[209] = 1;          // BLENDOPALPHA = ADD
        rs[52]  = 0;          // STENCILENABLE = FALSE
        rs[53]  = 1;          // STENCILFAIL = KEEP
        rs[54]  = 1;          // STENCILZFAIL = KEEP
        rs[55]  = 1;          // STENCILPASS = KEEP
        rs[56]  = 8;          // STENCILFUNC = ALWAYS
        rs[57]  = 0;          // STENCILREF = 0
        rs[58]  = 0xFFFFFFFFu;// STENCILMASK
        rs[59]  = 0xFFFFFFFFu;// STENCILWRITEMASK
        rs[154] = 0x3F800000u;// POINTSIZE = 1.0f
        rs[168] = 0xFu;       // COLORWRITEENABLE
        rs[190] = 0xFu;       // COLORWRITEENABLE1
        rs[191] = 0xFu;       // COLORWRITEENABLE2
        rs[192] = 0xFu;       // COLORWRITEENABLE3
        rs[194] = 0;          // SRGBWRITEENABLE = FALSE
        rs[174] = 0;          // SCISSORTESTENABLE = FALSE
        rs[185] = 0;          // TWOSIDEDSTENCILMODE = FALSE
        rs[186] = 1;          // CCW_STENCILFAIL
        rs[187] = 1;          // CCW_STENCILZFAIL
        rs[188] = 1;          // CCW_STENCILPASS
        rs[189] = 8;          // CCW_STENCILFUNC

        for (int s = 0; s < 16; ++s) {
            std::memset(ss[s], 0, sizeof(ss[s]));
            ss[s][1] = 1; // ADDRESSU = WRAP
            ss[s][2] = 1; // ADDRESSV = WRAP
            ss[s][3] = 1; // ADDRESSW = WRAP
            ss[s][5] = 2; // MAGFILTER = LINEAR
            ss[s][6] = 2; // MINFILTER = LINEAR
            ss[s][7] = 2; // MIPFILTER = LINEAR
            ss[s][10] = 1; // MAXANISOTROPY = 1
        }
        pso_dirty = true;
        ds_dirty = true;
        smp_dirty_mask = 0xFFFFu;
    }

    bool init_metal_device() {
        if (metal_initialized.load(std::memory_order_acquire)) return dev != nil;
        std::lock_guard<std::mutex> ilk(metal_init_mtx);
        if (metal_initialized.load(std::memory_order_relaxed)) return dev != nil;
        dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            std::fprintf(stderr, "[D3D9/Metal] WARNING: MTLCreateSystemDefaultDevice() returned nil (headless/sandbox?)\n");
            metal_initialized.store(true, std::memory_order_release);
            return false;
        }
        if (@available(macOS 11.0, *)) {
            supports_float32_filtering = [dev supports32BitFloatFiltering] ? true : false;
        } else {
            supports_float32_filtering = false;
        }
        queue = [dev newCommandQueue];
        std::fprintf(stderr, "[D3D9/Metal] Initialized Apple Metal GPU: %s\n", [[dev name] UTF8String]);

        // Load or create persistent MTLBinaryArchive so compiled Apple GPU PSO machine code persists across launches
        if (@available(macOS 11.0, *)) {
            std::string sr = VFS::instance().save_root();
            if (!sr.empty()) {
                binary_archive_path = sr + "/MetalPipelineCache_BPH8.bin";
                NSError* aerr = nil;
                id<MTLBinaryArchive> arch = nil;
                std::error_code ec;
                if (std::filesystem::is_regular_file(binary_archive_path, ec)) {
                    MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
                    ad.url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:binary_archive_path.c_str()]];
                    arch = [dev newBinaryArchiveWithDescriptor:ad error:&aerr];
                    if (arch) {
                        std::fprintf(stderr, "[D3D9/Metal] Loaded persistent MTLBinaryArchive (%llu KB)\n",
                                     static_cast<unsigned long long>(std::filesystem::file_size(binary_archive_path, ec) / 1024));
                    } else {
                        std::fprintf(stderr, "[D3D9/Metal] Rebuilding stale MTLBinaryArchive (%s)\n",
                                     aerr ? [[aerr localizedDescription] UTF8String] : "incompatible");
                    }
                }
                if (!arch) {
                    MTLBinaryArchiveDescriptor* ad = [[MTLBinaryArchiveDescriptor alloc] init];
                    ad.url = nil;
                    arch = [dev newBinaryArchiveWithDescriptor:ad error:&aerr];
                }
                binary_archive_obj = arch;
            }
        }

        // Kick off background pre-compilation of all cached BPH8 shaders immediately
        start_shader_cache_prewarm(dev);

        // Compile built-in blit & fallback shaders
        NSString* builtin_src = @R"MSL(
#include <metal_stdlib>
using namespace metal;
struct BlitOut { float4 pos [[position]]; float2 uv; };
struct BlitParams { float4 src_rect; float4 dst_rect; }; // xy=offset, zw=scale
vertex BlitOut blit_vs(uint vid [[vertex_id]], constant BlitParams& p [[buffer(0)]]) {
    float2 q[4] = { float2(0,0), float2(1,0), float2(0,1), float2(1,1) };
    float2 t = q[vid];
    float2 ndc = (p.dst_rect.xy + t * p.dst_rect.zw) * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    BlitOut o;
    o.pos = float4(ndc, 0.0f, 1.0f);
    o.uv = p.src_rect.xy + t * p.src_rect.zw;
    return o;
}
fragment float4 blit_ps(BlitOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]]) {
    return tex.sample(smp, in.uv);
}
fragment float4 present_gamma_ps(BlitOut in [[stage_in]],
                                 texture2d<float> tex [[texture(0)]],
                                 texture2d<float> lut [[texture(1)]],
                                 sampler smp [[sampler(0)]]) {
    float4 c = tex.sample(smp, in.uv);
    constexpr sampler lut_smp(coord::normalized, address::clamp_to_edge, filter::linear);
    float r = lut.sample(lut_smp, float2(saturate(c.r), 0.5f)).r;
    float g = lut.sample(lut_smp, float2(saturate(c.g), 0.5f)).g;
    float b = lut.sample(lut_smp, float2(saturate(c.b), 0.5f)).b;
    return float4(r, g, b, c.a);
}
fragment float4 resolve_msaa_ps(BlitOut in [[stage_in]], texture2d_ms<float> tex [[texture(0)]]) {
    uint2 dims = uint2(tex.get_width(), tex.get_height());
    uint2 px = clamp(uint2(in.uv * float2(dims)), uint2(0u), dims - uint2(1u));
    uint n = tex.get_num_samples();
    float4 sum = float4(0.0f);
    for (uint i = 0; i < n; ++i) sum += tex.read(px, i);
    return sum / float(max(n, 1u));
}
fragment float4 resolve_msaa_point_ps(BlitOut in [[stage_in]], texture2d_ms<float> tex [[texture(0)]]) {
    uint2 dims = uint2(tex.get_width(), tex.get_height());
    uint2 px = clamp(uint2(in.uv * float2(dims)), uint2(0u), dims - uint2(1u));
    return tex.read(px, 0);
}
fragment float4 resolve_depth_msaa_ps(BlitOut in [[stage_in]], depth2d_ms<float> tex [[texture(0)]]) {
    uint2 dims = uint2(tex.get_width(), tex.get_height());
    uint2 px = clamp(uint2(in.uv * float2(dims)), uint2(0u), dims - uint2(1u));
    float d = tex.read(px, 0);
    return float4(d, d, d, 1.0f);
}
fragment float4 present_gamma_msaa_ps(BlitOut in [[stage_in]],
                                      texture2d_ms<float> tex [[texture(0)]],
                                      texture2d<float> lut [[texture(1)]]) {
    uint2 dims = uint2(tex.get_width(), tex.get_height());
    uint2 px = clamp(uint2(in.uv * float2(dims)), uint2(0u), dims - uint2(1u));
    uint n = tex.get_num_samples();
    float4 sum = float4(0.0f);
    for (uint i = 0; i < n; ++i) sum += tex.read(px, i);
    float4 c = sum / float(max(n, 1u));
    constexpr sampler lut_smp(coord::normalized, address::clamp_to_edge, filter::linear);
    float r = lut.sample(lut_smp, float2(saturate(c.r), 0.5f)).r;
    float g = lut.sample(lut_smp, float2(saturate(c.g), 0.5f)).g;
    float b = lut.sample(lut_smp, float2(saturate(c.b), 0.5f)).b;
    return float4(r, g, b, c.a);
}
struct ClearParams {
    float4 rect;  // xy = uv min (0..1), zw = uv size
    float4 color; // rgba
    float depth;
    uint _p0; uint _p1; uint _p2;
};
struct ClearOut { float4 pos [[position]]; float4 color; };
vertex ClearOut clear_vs(uint vid [[vertex_id]], constant ClearParams& p [[buffer(0)]]) {
    float2 q[4] = { float2(0,0), float2(1,0), float2(0,1), float2(1,1) };
    float2 uv = p.rect.xy + q[vid] * p.rect.zw;
    float2 ndc = uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    ClearOut o;
    o.pos = float4(ndc, p.depth, 1.0f);
    o.color = p.color;
    return o;
}
struct ClearPsOut {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment ClearPsOut clear_ps(ClearOut in [[stage_in]]) {
    return { in.color, in.color, in.color, in.color };
}
struct FallbackIn {
    float4 pos [[attribute(0)]];
    float4 col [[attribute(4)]];
    float4 uv0 [[attribute(8)]];
};
struct FallbackOut {
    float4 pos [[position]];
    float psize [[point_size]];
    float4 col [[user(color0)]];
    float4 uv0 [[user(tc0)]];
};
vertex FallbackOut fallback_vs(FallbackIn in [[stage_in]], constant float4* c [[buffer(0)]]) {
    FallbackOut o;
    o.pos = float4(in.pos.xy, in.pos.z, 1.0f);
    o.psize = 1.0f;
    o.col = in.col;
    o.uv0 = in.uv0;
    return o;
}
fragment float4 fallback_ps(FallbackOut in [[stage_in]]) {
    return in.col;
}
)MSL";
        NSError* err = nil;
        builtin_lib = [dev newLibraryWithSource:builtin_src options:nil error:&err];
        if (builtin_lib) {
            blit_vs = [builtin_lib newFunctionWithName:@"blit_vs"];
            blit_ps = [builtin_lib newFunctionWithName:@"blit_ps"];
            present_gamma_ps = [builtin_lib newFunctionWithName:@"present_gamma_ps"];
            resolve_msaa_ps = [builtin_lib newFunctionWithName:@"resolve_msaa_ps"];
            resolve_msaa_point_ps = [builtin_lib newFunctionWithName:@"resolve_msaa_point_ps"];
            resolve_depth_msaa_ps = [builtin_lib newFunctionWithName:@"resolve_depth_msaa_ps"];
            present_gamma_msaa_ps = [builtin_lib newFunctionWithName:@"present_gamma_msaa_ps"];
            clear_vs = [builtin_lib newFunctionWithName:@"clear_vs"];
            clear_ps = [builtin_lib newFunctionWithName:@"clear_ps"];
            fallback_vs = [builtin_lib newFunctionWithName:@"fallback_vs"];
            fallback_ps = [builtin_lib newFunctionWithName:@"fallback_ps"];
        } else if (err) {
            std::fprintf(stderr, "[D3D9/Metal] Builtin shader compile error: %s\n", [[err localizedDescription] UTF8String]);
        }

        // Initialize identity gamma ramp & 256x1 LUT texture for Dev::SetGammaRamp
        for (int ch = 0; ch < 3; ++ch) {
            for (int i = 0; i < 256; ++i) {
                gamma_ramp[ch][i] = static_cast<uint16_t>((i << 8) | i);
            }
        }
        {
            MTLTextureDescriptor* gd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:256 height:1 mipmapped:NO];
            gd.usage = MTLTextureUsageShaderRead;
            gd.storageMode = MTLStorageModeShared;
            gamma_lut_tex = [dev newTextureWithDescriptor:gd];
            uint8_t ident[256 * 4];
            for (int i = 0; i < 256; ++i) {
                ident[i * 4 + 0] = static_cast<uint8_t>(i);
                ident[i * 4 + 1] = static_cast<uint8_t>(i);
                ident[i * 4 + 2] = static_cast<uint8_t>(i);
                ident[i * 4 + 3] = 255;
            }
            [gamma_lut_tex replaceRegion:MTLRegionMake2D(0, 0, 256, 1) mipmapLevel:0 withBytes:ident bytesPerRow:256 * 4];
        }

        // Create 1x1 dummy textures (2D, Cube, 3D) so unbound sampler slots never crash Metal
        uint32_t white = 0xFFFFFFFFu;
        MTLTextureDescriptor* d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1 height:1 mipmapped:NO];
        d2.usage = MTLTextureUsageShaderRead;
        dummy_tex2d = [dev newTextureWithDescriptor:d2];
        [dummy_tex2d replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&white bytesPerRow:4];

        MTLTextureDescriptor* dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm size:1 mipmapped:NO];
        dc.usage = MTLTextureUsageShaderRead;
        dummy_texcube = [dev newTextureWithDescriptor:dc];
        for (int f = 0; f < 6; ++f) {
            [dummy_texcube replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:f withBytes:&white bytesPerRow:4 bytesPerImage:4];
        }

        MTLTextureDescriptor* d3 = [[MTLTextureDescriptor alloc] init];
        d3.textureType = MTLTextureType3D;
        d3.pixelFormat = MTLPixelFormatBGRA8Unorm;
        d3.width = 1; d3.height = 1; d3.depth = 1;
        d3.usage = MTLTextureUsageShaderRead;
        dummy_tex3d = [dev newTextureWithDescriptor:d3];
        [dummy_tex3d replaceRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1) mipmapLevel:0 slice:0 withBytes:&white bytesPerRow:4 bytesPerImage:4];

        MTLSamplerDescriptor* ls = [[MTLSamplerDescriptor alloc] init];
        ls.minFilter = MTLSamplerMinMagFilterLinear;
        ls.magFilter = MTLSamplerMinMagFilterLinear;
        linear_sampler = [dev newSamplerStateWithDescriptor:ls];

        MTLSamplerDescriptor* ps = [[MTLSamplerDescriptor alloc] init];
        ps.minFilter = MTLSamplerMinMagFilterNearest;
        ps.magFilter = MTLSamplerMinMagFilterNearest;
        point_sampler = [dev newSamplerStateWithDescriptor:ps];

        for (int i = 0; i < 3; ++i) {
            ring_buf[i] = [dev newBufferWithLength:RING_SIZE options:MTLResourceStorageModeShared];
            ring_ptr[i] = ring_buf[i] ? static_cast<uint8_t*>(ring_buf[i].contents) : nullptr;
        }
        // 3 frames in flight: current frame + 2 queued; waited on outside g.mtx after Present commits
        frame_sema = dispatch_semaphore_create(2);
        mach_timebase_info(&perf_tb);
#if defined(__aarch64__)
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(perf_cntfrq));
#endif
        if (const char* pe = std::getenv("BP_PERF")) {
            perf_enabled = (pe[0] != '\0' && pe[0] != '0');
            if (perf_enabled) perf_start_window();
        }
        metal_initialized.store(true, std::memory_order_release);
        return true;
    }

    id<MTLRenderPipelineState> create_pso_with_archive(MTLRenderPipelineDescriptor* pd, const char* dbg_tag) {
        if (@available(macOS 11.0, *)) {
            id<MTLBinaryArchive> arch = (id<MTLBinaryArchive>)binary_archive_obj;
            if (arch) {
                NSError* miss_err = nil;
                id<MTLRenderPipelineState> cached_pso = nil;
                {
                    std::lock_guard<std::mutex> alk(archive_mtx);
                    pd.binaryArchives = @[arch];
                    cached_pso = [dev newRenderPipelineStateWithDescriptor:pd
                                                                   options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                reflection:nil
                                                                     error:&miss_err];
                }
                if (cached_pso) {
                    archive_hits.fetch_add(1, std::memory_order_relaxed);
                    return cached_pso;
                }
                pd.binaryArchives = nil;
                NSError* err = nil;
                id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
                if (!pso && err) {
                    std::fprintf(stderr, "[D3D9/Metal] PSO creation error (%s): %s\n",
                                 dbg_tag, [[err localizedDescription] UTF8String]);
                    return nil;
                }
                if (pso) {
                    archive_misses.fetch_add(1, std::memory_order_relaxed);
                    NSError* add_err = nil;
                    std::lock_guard<std::mutex> alk(archive_mtx);
                    if ([arch addRenderPipelineFunctionsWithDescriptor:pd error:&add_err]) {
                        archive_dirty.store(true, std::memory_order_release);
                        archive_last_add_ns.store(perf_now_ns(), std::memory_order_relaxed);
                    }
                }
                return pso;
            }
        }
        NSError* err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!pso && err) {
            std::fprintf(stderr, "[D3D9/Metal] PSO creation error (%s): %s\n",
                         dbg_tag, [[err localizedDescription] UTF8String]);
        }
        return pso;
    }

    void flush_binary_archive(bool async) {
        if (!binary_archive_obj || binary_archive_path.empty()) return;
        if (!async) {
            while (archive_saving.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (!archive_dirty.load(std::memory_order_acquire)) return;
        if (archive_saving.exchange(true)) return;
        archive_dirty.store(false, std::memory_order_release);

        auto do_save = [this]() {
            @autoreleasepool {
                if (@available(macOS 11.0, *)) {
                    id<MTLBinaryArchive> arch = (id<MTLBinaryArchive>)binary_archive_obj;
                    if (arch) {
                        std::string tmp_path = binary_archive_path + ".tmp";
                        NSURL* tmp_url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:tmp_path.c_str()]];
                        NSError* err = nil;
                        bool ok = false;
                        {
                            std::lock_guard<std::mutex> alk(archive_mtx);
                            ok = [arch serializeToURL:tmp_url error:&err];
                        }
                        if (ok) {
                            if (std::rename(tmp_path.c_str(), binary_archive_path.c_str()) == 0) {
                                std::error_code ec;
                                auto sz = std::filesystem::file_size(binary_archive_path, ec);
                                std::fprintf(stderr, "[D3D9/Metal] Saved MTLBinaryArchive (%llu KB, hits=%u, new=%u)\n",
                                             static_cast<unsigned long long>(sz / 1024),
                                             archive_hits.load(std::memory_order_relaxed),
                                             archive_misses.load(std::memory_order_relaxed));
                            } else {
                                std::remove(tmp_path.c_str());
                            }
                        } else {
                            std::remove(tmp_path.c_str());
                        }
                    }
                }
            }
            archive_saving.store(false, std::memory_order_release);
        };

        if (async) {
            std::thread(do_save).detach();
        } else {
            do_save();
        }
    }

    uint32_t ring_alloc(const void* data, uint32_t size, __unsafe_unretained id<MTLBuffer>& out_buf) {
        uint32_t aligned = (ring_off + 15u) & ~15u;
        if (aligned + size > RING_SIZE) {
            uint32_t alloc_sz = std::max(16u, (size + 15u) & ~15u);
            id<MTLBuffer> tmp = dev ? [dev newBufferWithLength:alloc_sz options:MTLResourceStorageModeShared] : nil;
            if (tmp) {
                if (data && size > 0) std::memcpy(tmp.contents, data, size);
                retired_overflow_bufs.push_back(tmp);
                out_buf = tmp;
                return 0u;
            }
            out_buf = nil;
            return 0u;
        }
        out_buf = ring_buf[ring_frame];
        uint8_t* base = ring_ptr[ring_frame];
        if (base && data && size > 0) {
            std::memcpy(base + aligned, data, size);
        }
        ring_off = aligned + size;
        return aligned;
    }

    void ensure_cmd_buf() {
        if (!dev || !queue) return;
        if (!cmd_buf) {
            cmd_buf = [queue commandBuffer];
        }
    }

    void end_render_pass() {
        if (enc) {
            [enc endEncoding];
            enc = nil;
        }
        pass_active = false;
        active_pass_has_ds = false;
        reset_encoder_state();
    }

    std::shared_ptr<SurfaceObj> get_surface(uint32_t surf_va) {
        if (!surf_va) return nullptr;
        auto it = surfaces.find(get_com_id(surf_va));
        return (it != surfaces.end()) ? it->second : nullptr;
    }

    std::shared_ptr<TextureObj> get_texture(uint32_t tex_va) {
        if (!tex_va) return nullptr;
        auto it = textures.find(get_com_id(tex_va));
        return (it != textures.end()) ? it->second : nullptr;
    }

    uint32_t create_backbuffers(uint32_t w, uint32_t h, uint8_t sample_count = 1) {
        bb_width = std::max(1u, w);
        bb_height = std::max(1u, h);
        bb_sample_count = normalize_sample_count(dev, sample_count);
        vp = {0, 0, bb_width, bb_height, 0.0f, 1.0f};
        scissor = {0, 0, static_cast<int32_t>(bb_width), static_cast<int32_t>(bb_height)};

        // Attach CAMetalLayer to SDL3 window (render at exact physical Retina bb_width x bb_height)
        if (dev && !metal_layer) {
            SDL_Window* win = static_cast<SDL_Window*>(get_sdl_window_for_hwnd(focus_hwnd));
            if (win) {
                if (pthread_main_np() && (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) == 0) {
                    float scale = SDL_GetWindowDisplayScale(win);
                    if (scale < 1.0f) scale = 1.0f;
                    int pt_w = std::max(640, static_cast<int>(std::lround(bb_width / scale)));
                    int pt_h = std::max(480, static_cast<int>(std::lround(bb_height / scale)));
                    SDL_SetWindowSize(win, pt_w, pt_h);
                }
                sdl_metal_view = SDL_Metal_CreateView(win);
                if (sdl_metal_view) {
                    metal_layer = (__bridge CAMetalLayer*)SDL_Metal_GetLayer(sdl_metal_view);
                    metal_layer.device = dev;
                    metal_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
                    metal_layer.framebufferOnly = NO;
                    metal_layer.drawableSize = CGSizeMake(bb_width, bb_height);
                }
            }
        } else if (metal_layer) {
            SDL_Window* win = static_cast<SDL_Window*>(get_sdl_window_for_hwnd(focus_hwnd));
            if (win && pthread_main_np() && (SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) == 0) {
                float scale = SDL_GetWindowDisplayScale(win);
                if (scale < 1.0f) scale = 1.0f;
                int pt_w = std::max(640, static_cast<int>(std::lround(bb_width / scale)));
                int pt_h = std::max(480, static_cast<int>(std::lround(bb_height / scale)));
                SDL_SetWindowSize(win, pt_w, pt_h);
            }
            metal_layer.drawableSize = CGSizeMake(bb_width, bb_height);
        }

        // Retire previous backbuffer/depth textures cleanly on Dev::Reset
        if (bb_tex_id && textures.count(bb_tex_id)) {
            retired_tex_objs.push_back(textures[bb_tex_id]);
            textures.erase(bb_tex_id);
        }
        if (bb_surf_id) surfaces.erase(bb_surf_id);
        if (ds_tex_id && textures.count(ds_tex_id)) {
            retired_tex_objs.push_back(textures[ds_tex_id]);
            textures.erase(ds_tex_id);
        }
        if (ds_surf_id) surfaces.erase(ds_surf_id);

        // Create offscreen backbuffer color texture
        auto bb_tex = std::make_shared<TextureObj>();
        bb_tex->obj_id = next_id++;
        bb_tex->kind = 3;
        bb_tex->width = bb_width;
        bb_tex->height = bb_height;
        bb_tex->d3d_fmt = D3DFMT_A8R8G8B8;
        bb_tex->sample_count = bb_sample_count;
        if (dev) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:bb_width
                                                                                         height:bb_height
                                                                                      mipmapped:NO];
            if (bb_sample_count > 1) {
                td.textureType = MTLTextureType2DMultisample;
                td.sampleCount = bb_sample_count;
            }
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            td.storageMode = MTLStorageModePrivate;
            bb_tex->mtl_tex = [dev newTextureWithDescriptor:td];
        }
        textures[bb_tex->obj_id] = bb_tex;
        bb_tex_id = bb_tex->obj_id;

        auto bb_s = std::make_shared<SurfaceObj>();
        bb_s->id = next_id++;
        bb_s->tex_id = bb_tex->obj_id;
        bb_s->width = bb_width;
        bb_s->height = bb_height;
        bb_s->d3d_fmt = D3DFMT_A8R8G8B8;
        bb_s->sample_count = bb_sample_count;
        surfaces[bb_s->id] = bb_s;
        bb_surf_id = bb_s->id;
        bb_surf_va = alloc_com_obj(vt_surface, bb_s->id);

        // Create default depth-stencil texture
        auto ds_tex = std::make_shared<TextureObj>();
        ds_tex->obj_id = next_id++;
        ds_tex->kind = 3;
        ds_tex->width = bb_width;
        ds_tex->height = bb_height;
        ds_tex->d3d_fmt = D3DFMT_D24S8;
        ds_tex->sample_count = bb_sample_count;
        ds_tex->is_depth = true;
        if (dev) {
            MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                          width:bb_width
                                                                                         height:bb_height
                                                                                      mipmapped:NO];
            if (bb_sample_count > 1) {
                td.textureType = MTLTextureType2DMultisample;
                td.sampleCount = bb_sample_count;
            }
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            td.storageMode = MTLStorageModePrivate;
            ds_tex->mtl_tex = [dev newTextureWithDescriptor:td];
        }
        textures[ds_tex->obj_id] = ds_tex;
        ds_tex_id = ds_tex->obj_id;

        auto ds_s = std::make_shared<SurfaceObj>();
        ds_s->id = next_id++;
        ds_s->tex_id = ds_tex->obj_id;
        ds_s->width = bb_width;
        ds_s->height = bb_height;
        ds_s->d3d_fmt = D3DFMT_D24S8;
        ds_s->sample_count = bb_sample_count;
        surfaces[ds_s->id] = ds_s;
        ds_surf_id = ds_s->id;
        ds_surf_va = alloc_com_obj(vt_surface, ds_s->id);

        cur_rt_va[0] = bb_surf_va;
        cur_rt_va[1] = cur_rt_va[2] = cur_rt_va[3] = 0;
        cur_ds_va = ds_surf_va;
        cur_ds_is_d16 = false;
        pso_dirty = true;
        return S_OK_VAL;
    }

    id<MTLTexture> get_rt_texture(const std::shared_ptr<TextureObj>& t, bool srgb_write) {
        if (!t || !t->mtl_tex) return nil;
        if (!srgb_write) return t->mtl_tex;
        MTLPixelFormat sf = srgb_view_format_for(t->mtl_tex.pixelFormat);
        if (sf == MTLPixelFormatInvalid) return t->mtl_tex;
        if (!t->srgb_view && (t->mtl_tex.usage & MTLTextureUsagePixelFormatView)) {
            t->srgb_view = [t->mtl_tex newTextureViewWithPixelFormat:sf];
        }
        return t->srgb_view ? t->srgb_view : t->mtl_tex;
    }

    const id<MTLTexture>& get_sample_texture_slow(const std::shared_ptr<TextureObj>& t, bool srgb_read) {
        static const id<MTLTexture> kNilTex = nil;
        if (!t || !t->mtl_tex) return kNilTex;
        if (srgb_read) {
            if (t->srgb_sample_view) return t->srgb_sample_view;
            MTLPixelFormat sf = srgb_view_format_for(t->mtl_tex.pixelFormat);
            if (sf != MTLPixelFormatInvalid && (t->mtl_tex.usage & MTLTextureUsagePixelFormatView)) {
                MTLTextureSwizzleChannels sw{};
                if (t->needs_swizzle_view && get_d3d_swizzle(t->d3d_fmt, sw)) {
                    NSRange lvls = NSMakeRange(0, t->mtl_tex.mipmapLevelCount);
                    NSRange slices = NSMakeRange(0, t->mtl_tex.textureType == MTLTextureTypeCube ? 6 : t->mtl_tex.arrayLength);
                    t->srgb_sample_view = [t->mtl_tex newTextureViewWithPixelFormat:sf
                                                                        textureType:t->mtl_tex.textureType
                                                                             levels:lvls
                                                                             slices:slices
                                                                            swizzle:sw];
                } else {
                    t->srgb_sample_view = [t->mtl_tex newTextureViewWithPixelFormat:sf];
                }
                if (t->srgb_sample_view) return t->srgb_sample_view;
            }
        }
        if (t->needs_swizzle_view) {
            if (t->sample_view) return t->sample_view;
            MTLTextureSwizzleChannels sw{};
            if ((t->mtl_tex.usage & MTLTextureUsagePixelFormatView) && get_d3d_swizzle(t->d3d_fmt, sw)) {
                NSRange lvls = NSMakeRange(0, t->mtl_tex.mipmapLevelCount);
                NSRange slices = NSMakeRange(0, t->mtl_tex.textureType == MTLTextureTypeCube ? 6 : t->mtl_tex.arrayLength);
                t->sample_view = [t->mtl_tex newTextureViewWithPixelFormat:t->mtl_tex.pixelFormat
                                                               textureType:t->mtl_tex.textureType
                                                                    levels:lvls
                                                                    slices:slices
                                                                   swizzle:sw];
                if (t->sample_view) return t->sample_view;
            }
        }
        return t->mtl_tex;
    }

    inline const id<MTLTexture>& get_sample_texture(const std::shared_ptr<TextureObj>& t, bool srgb_read) {
        static const id<MTLTexture> kNilTex = nil;
        if (!t || !t->mtl_tex) return kNilTex;
        if (__builtin_expect(!srgb_read && !t->needs_swizzle_view, 1)) return t->mtl_tex;
        return get_sample_texture_slow(t, srgb_read);
    }

    bool begin_render_pass_if_needed() {
        if (!dev) return false;
        if (pass_active && enc) return true;

        ensure_cmd_buf();
        if (!cmd_buf) return false;

        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        bool has_any_att = false;
        uint32_t rt_w = bb_width, rt_h = bb_height;
        uint8_t pass_samples = 1;
        uint8_t rt_mask = 0;
        bool srgb_write = (rs[194] != 0);

        for (int i = 0; i < 4; ++i) {
            auto s = get_surface(cur_rt_va[i]);
            if (!s) continue;
            auto t = textures.count(s->tex_id) ? textures[s->tex_id] : nullptr;
            if (!t || !t->mtl_tex || t->is_null_rt) continue;
            uint8_t ts = std::max<uint8_t>(1, static_cast<uint8_t>(t->mtl_tex.sampleCount));
            if (has_any_att && ts != pass_samples) continue;
            id<MTLTexture> att_tex = get_rt_texture(t, srgb_write);
            rpd.colorAttachments[i].texture = att_tex;
            rpd.colorAttachments[i].level = s->level;
            rpd.colorAttachments[i].slice = s->slice;
            rpd.colorAttachments[i].loadAction = pending_clear_color ? MTLLoadActionClear : MTLLoadActionLoad;
            // D3D9 Clear() writes raw ARGB values without sRGB encoding; compensate if clearing an sRGB view
            MTLClearColor cc = clear_color;
            if (pending_clear_color &&
                (att_tex.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB || att_tex.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB)) {
                cc = MTLClearColorMake(srgb_to_linear_channel(cc.red),
                                       srgb_to_linear_channel(cc.green),
                                       srgb_to_linear_channel(cc.blue),
                                       cc.alpha);
            } else if (pending_clear_color && att_tex.pixelFormat == MTLPixelFormatR32Float &&
                       cc.red > 0.995 && cc.red < 0.999) {
                // Burnout clears the MSAA R32F depth copy to 0xFEFEFEFE (254/255 = 0.996078)
                // to avoid frac(1.0) == 0.0, which falls just below SSAO's `if (z > 0.999)`
                // sky early-out and causes dark blurry halos around overhead cables and thin
                // sky silhouettes when MSAA + SSAO are both enabled. Promoting 0xFE/255 to
                // 0.9995 preserves frac(z) == z while restoring the intended sky early-out.
                cc = MTLClearColorMake(0.9995, 0.9995, 0.9995, 1.0);
            }
            rpd.colorAttachments[i].clearColor = cc;
            rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
            if (!has_any_att) { rt_w = s->width; rt_h = s->height; pass_samples = ts; }
            else { rt_w = std::min(rt_w, s->width); rt_h = std::min(rt_h, s->height); }
            rt_mask |= static_cast<uint8_t>(1u << i);
            has_any_att = true;
        }

        auto ds = get_surface(cur_ds_va);
        bool attached_ds = false;
        if (ds && textures.count(ds->tex_id)) {
            auto dt = textures[ds->tex_id];
            uint8_t ds_samples = (dt && dt->mtl_tex) ? std::max<uint8_t>(1, static_cast<uint8_t>(dt->mtl_tex.sampleCount)) : 1;
            // Only attach DS if no color RT is bound OR DS is at least as large as RT0 AND has matching sampleCount
            // (Metal shrinks render pass dimensions to min(color, depth) and forbids mismatched attachment sampleCount!)
            if (dt && dt->mtl_tex && (!has_any_att || (ds->width >= rt_w && ds->height >= rt_h && ds_samples == pass_samples))) {
                rpd.depthAttachment.texture = dt->mtl_tex;
                rpd.depthAttachment.level = ds->level;
                rpd.depthAttachment.slice = ds->slice;
                rpd.depthAttachment.loadAction = pending_clear_depth ? MTLLoadActionClear : MTLLoadActionLoad;
                rpd.depthAttachment.clearDepth = clear_depth;
                rpd.depthAttachment.storeAction = MTLStoreActionStore;
                if (dt->mtl_tex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
                    rpd.stencilAttachment.texture = dt->mtl_tex;
                    rpd.stencilAttachment.level = ds->level;
                    rpd.stencilAttachment.slice = ds->slice;
                    rpd.stencilAttachment.loadAction = pending_clear_stencil ? MTLLoadActionClear : MTLLoadActionLoad;
                    rpd.stencilAttachment.clearStencil = clear_stencil;
                    rpd.stencilAttachment.storeAction = MTLStoreActionStore;
                }
                if (!has_any_att) { rt_w = ds->width; rt_h = ds->height; pass_samples = ds_samples; }
                has_any_att = true;
                attached_ds = true;
            }
        }

        if (!has_any_att) {
            pending_clear_color = pending_clear_depth = pending_clear_stencil = false;
            return false;
        }
        pending_clear_color = pending_clear_depth = pending_clear_stencil = false;

        enc = [cmd_buf renderCommandEncoderWithDescriptor:rpd];
        if (!enc) return false;
        pass_active = true;
        if (active_pass_has_ds != attached_ds || active_sample_count != pass_samples || active_rt_mask != rt_mask) {
            pso_dirty = true;
        }
        active_pass_has_ds = attached_ds;
        active_sample_count = pass_samples;
        active_rt_mask = rt_mask;
        active_rt_w = rt_w;
        active_rt_h = rt_h;
        reset_encoder_state();

        // Apply viewport & scissor clamped to target dimensions
        MTLViewport mvp;
        mvp.originX = std::min<double>(vp.x, rt_w);
        mvp.originY = std::min<double>(vp.y, rt_h);
        mvp.width   = std::max<double>(1.0, std::min<double>(vp.w ? vp.w : rt_w, rt_w - mvp.originX));
        mvp.height  = std::max<double>(1.0, std::min<double>(vp.h ? vp.h : rt_h, rt_h - mvp.originY));
        mvp.znear   = vp.minz;
        mvp.zfar    = vp.maxz;
        active_vp_w = static_cast<float>(mvp.width);
        active_vp_h = static_cast<float>(mvp.height);
        [enc setViewport:mvp];

        if (rs[174]) {
            uint32_t sx = static_cast<uint32_t>(std::clamp<int32_t>(scissor.l, 0, static_cast<int32_t>(rt_w)));
            uint32_t sy = static_cast<uint32_t>(std::clamp<int32_t>(scissor.t, 0, static_cast<int32_t>(rt_h)));
            uint32_t sr = static_cast<uint32_t>(std::clamp<int32_t>(scissor.r, static_cast<int32_t>(sx), static_cast<int32_t>(rt_w)));
            uint32_t sb = static_cast<uint32_t>(std::clamp<int32_t>(scissor.b, static_cast<int32_t>(sy), static_cast<int32_t>(rt_h)));
            if (sr > sx && sb > sy) {
                [enc setScissorRect:MTLScissorRect{sx, sy, sr - sx, sb - sy}];
            }
        }
        return true;
    }

    static MTLBlendFactor d3d_blend(uint8_t b) {
        switch (b) {
            case 1: return MTLBlendFactorZero;
            case 2: return MTLBlendFactorOne;
            case 3: return MTLBlendFactorSourceColor;
            case 4: return MTLBlendFactorOneMinusSourceColor;
            case 5: return MTLBlendFactorSourceAlpha;
            case 6: return MTLBlendFactorOneMinusSourceAlpha;
            case 7: return MTLBlendFactorDestinationAlpha;
            case 8: return MTLBlendFactorOneMinusDestinationAlpha;
            case 9: return MTLBlendFactorDestinationColor;
            case 10: return MTLBlendFactorOneMinusDestinationColor;
            case 11: return MTLBlendFactorSourceAlphaSaturated;
            case 14: return MTLBlendFactorBlendColor;
            case 15: return MTLBlendFactorOneMinusBlendColor;
            default: return MTLBlendFactorOne;
        }
    }

    static MTLBlendOperation d3d_blend_op(uint8_t op) {
        switch (op) {
            case 1: return MTLBlendOperationAdd;
            case 2: return MTLBlendOperationSubtract;
            case 3: return MTLBlendOperationReverseSubtract;
            case 4: return MTLBlendOperationMin;
            case 5: return MTLBlendOperationMax;
            default: return MTLBlendOperationAdd;
        }
    }

    static MTLCompareFunction d3d_cmp(uint8_t f) {
        switch (f) {
            case 1: return MTLCompareFunctionNever;
            case 2: return MTLCompareFunctionLess;
            case 3: return MTLCompareFunctionEqual;
            case 4: return MTLCompareFunctionLessEqual;
            case 5: return MTLCompareFunctionGreater;
            case 6: return MTLCompareFunctionNotEqual;
            case 7: return MTLCompareFunctionGreaterEqual;
            case 8: return MTLCompareFunctionAlways;
            default: return MTLCompareFunctionLessEqual;
        }
    }

    static MTLStencilOperation d3d_stencil_op(uint8_t op) {
        switch (op) {
            case 1: return MTLStencilOperationKeep;
            case 2: return MTLStencilOperationZero;
            case 3: return MTLStencilOperationReplace;
            case 4: return MTLStencilOperationIncrementClamp;
            case 5: return MTLStencilOperationDecrementClamp;
            case 6: return MTLStencilOperationInvert;
            case 7: return MTLStencilOperationIncrementWrap;
            case 8: return MTLStencilOperationDecrementWrap;
            default: return MTLStencilOperationKeep;
        }
    }

    static MTLVertexFormat d3d_decl_type(uint8_t t) {
        switch (t) {
            case 0:  return MTLVertexFormatFloat;                // FLOAT1
            case 1:  return MTLVertexFormatFloat2;               // FLOAT2
            case 2:  return MTLVertexFormatFloat3;               // FLOAT3
            case 3:  return MTLVertexFormatFloat4;               // FLOAT4
            case 4:  return MTLVertexFormatUChar4Normalized_BGRA; // D3DCOLOR
            case 5:  return MTLVertexFormatUChar4;               // UBYTE4
            case 6:  return MTLVertexFormatShort2;               // SHORT2
            case 7:  return MTLVertexFormatShort4;               // SHORT4
            case 8:  return MTLVertexFormatUChar4Normalized;     // UBYTE4N
            case 9:  return MTLVertexFormatShort2Normalized;     // SHORT2N
            case 10: return MTLVertexFormatShort4Normalized;     // SHORT4N
            case 11: return MTLVertexFormatUShort2Normalized;    // USHORT2N
            case 12: return MTLVertexFormatUShort4Normalized;    // USHORT4N
            case 13: return MTLVertexFormatUInt1010102Normalized;// UDEC3
            case 14: return MTLVertexFormatInt1010102Normalized; // DEC3N
            case 15: return MTLVertexFormatHalf2;                // FLOAT16_2
            case 16: return MTLVertexFormatHalf4;                // FLOAT16_4
            default: return MTLVertexFormatFloat4;
        }
    }

    static int d3d_usage_to_metal_attr(uint8_t usage, uint8_t idx) {
        switch (usage) {
            case 0:  return 0; // POSITION
            case 1:  return 7; // BLENDWEIGHT
            case 2:  return 6; // BLENDINDICES
            case 3:  return 1; // NORMAL
            case 4:  return 17; // PSIZE
            case 5:  return (idx <= 8) ? (8 + idx) : -1; // TEXCOORD
            case 6:  return 2; // TANGENT
            case 7:  return 3; // BINORMAL
            case 9:  return 0; // POSITIONT
            case 10: return (idx == 0) ? 4 : 5; // COLOR
            default: return -1;
        }
    }

    id<MTLDepthStencilState> get_depth_stencil_state() {
        DepthKey k;
        k.z_en      = rs[7] ? 1 : 0;
        k.z_write   = (rs[7] && rs[14]) ? 1 : 0;
        k.z_func    = static_cast<uint8_t>(rs[23] ? rs[23] : 4);
        k.st_en     = rs[52] ? 1 : 0;
        k.st_fail   = static_cast<uint8_t>(rs[53] ? rs[53] : 1);
        k.st_zfail  = static_cast<uint8_t>(rs[54] ? rs[54] : 1);
        k.st_pass   = static_cast<uint8_t>(rs[55] ? rs[55] : 1);
        k.st_func   = static_cast<uint8_t>(rs[56] ? rs[56] : 8);
        k.st_rmask  = static_cast<uint8_t>(rs[58] & 0xFFu);
        k.st_wmask  = static_cast<uint8_t>(rs[59] & 0xFFu);
        k.two_sided = rs[185] ? 1 : 0;
        k.ccw_fail  = static_cast<uint8_t>(rs[186] ? rs[186] : 1);
        k.ccw_zfail = static_cast<uint8_t>(rs[187] ? rs[187] : 1);
        k.ccw_pass  = static_cast<uint8_t>(rs[188] ? rs[188] : 1);
        k.ccw_func  = static_cast<uint8_t>(rs[189] ? rs[189] : 8);

        auto it = depth_cache.find(k);
        if (it != depth_cache.end()) return it->second;

        MTLDepthStencilDescriptor* d = [[MTLDepthStencilDescriptor alloc] init];
        d.depthCompareFunction = k.z_en ? d3d_cmp(k.z_func) : MTLCompareFunctionAlways;
        d.depthWriteEnabled = k.z_write ? YES : NO;
        if (k.st_en) {
            MTLStencilDescriptor* f = [[MTLStencilDescriptor alloc] init];
            f.stencilCompareFunction = d3d_cmp(k.st_func);
            f.stencilFailureOperation = d3d_stencil_op(k.st_fail);
            f.depthFailureOperation = d3d_stencil_op(k.st_zfail);
            f.depthStencilPassOperation = d3d_stencil_op(k.st_pass);
            f.readMask = k.st_rmask;
            f.writeMask = k.st_wmask;
            d.frontFaceStencil = f;
            if (k.two_sided) {
                MTLStencilDescriptor* b = [[MTLStencilDescriptor alloc] init];
                b.stencilCompareFunction = d3d_cmp(k.ccw_func);
                b.stencilFailureOperation = d3d_stencil_op(k.ccw_fail);
                b.depthFailureOperation = d3d_stencil_op(k.ccw_zfail);
                b.depthStencilPassOperation = d3d_stencil_op(k.ccw_pass);
                b.readMask = k.st_rmask;
                b.writeMask = k.st_wmask;
                d.backFaceStencil = b;
            } else {
                d.backFaceStencil = f;
            }
        }
        id<MTLDepthStencilState> st = [dev newDepthStencilStateWithDescriptor:d];
        depth_cache[k] = st;
        return st;
    }

    static MTLSamplerAddressMode d3d_addr(uint8_t a) {
        switch (a) {
            case 1: return MTLSamplerAddressModeRepeat;
            case 2: return MTLSamplerAddressModeMirrorRepeat;
            case 3: return MTLSamplerAddressModeClampToEdge;
            case 4: return MTLSamplerAddressModeClampToBorderColor;
            case 5: return MTLSamplerAddressModeMirrorClampToEdge;
            default: return MTLSamplerAddressModeRepeat;
        }
    }

    id<MTLSamplerState> get_sampler_state(int stage, bool force_nearest = false) {
        SamplerKey k;
        k.addr_u = static_cast<uint8_t>(ss[stage][1] ? ss[stage][1] : 1);
        k.addr_v = static_cast<uint8_t>(ss[stage][2] ? ss[stage][2] : 1);
        k.addr_w = static_cast<uint8_t>(ss[stage][3] ? ss[stage][3] : 1);
        k.mag_f  = force_nearest ? 1u : static_cast<uint8_t>(ss[stage][5] ? ss[stage][5] : 2);
        k.min_f  = force_nearest ? 1u : static_cast<uint8_t>(ss[stage][6] ? ss[stage][6] : 2);
        k.mip_f  = force_nearest ? 0u : static_cast<uint8_t>(ss[stage][7]);
        k.aniso  = force_nearest ? 1u : static_cast<uint8_t>(std::clamp<uint32_t>(ss[stage][10], 1, 16));
        uint32_t bc = ss[stage][4];
        if ((bc & 0x00FFFFFFu) >= 0x00808080u) k.border_mode = 2;      // OpaqueWhite
        else if ((bc >> 24) >= 0x80u) k.border_mode = 1;               // OpaqueBlack
        else k.border_mode = 0;                                        // TransparentBlack
        k.max_mip = static_cast<uint8_t>(std::min<uint32_t>(ss[stage][9], 15u));
        k.force_nearest = force_nearest ? 1u : 0u;

        auto it = sampler_cache.find(k);
        if (it != sampler_cache.end()) return it->second;

        MTLSamplerDescriptor* d = [[MTLSamplerDescriptor alloc] init];
        d.sAddressMode = d3d_addr(k.addr_u);
        d.tAddressMode = d3d_addr(k.addr_v);
        d.rAddressMode = d3d_addr(k.addr_w);
        if (k.addr_u == 4 || k.addr_v == 4 || k.addr_w == 4) {
            if (k.border_mode == 2) d.borderColor = MTLSamplerBorderColorOpaqueWhite;
            else if (k.border_mode == 1) d.borderColor = MTLSamplerBorderColorOpaqueBlack;
            else d.borderColor = MTLSamplerBorderColorTransparentBlack;
        }
        d.minFilter = (k.min_f == 1) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
        d.magFilter = (k.mag_f == 1) ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
        if (k.mip_f == 0 && k.max_mip > 0) {
            // D3DSAMP_MIPFILTER=NONE with non-zero MAXMIPLEVEL locks sampling to max_mip
            d.mipFilter = MTLSamplerMipFilterNearest;
            d.lodMinClamp = static_cast<float>(k.max_mip);
            d.lodMaxClamp = static_cast<float>(k.max_mip);
        } else {
            d.mipFilter = (k.mip_f == 0) ? MTLSamplerMipFilterNotMipmapped
                        : (k.mip_f == 1 ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear);
            d.lodMinClamp = static_cast<float>(k.max_mip);
        }
        d.maxAnisotropy = (k.min_f == 3 || k.mag_f == 3) ? k.aniso : 1;
        id<MTLSamplerState> st = [dev newSamplerStateWithDescriptor:d];
        sampler_cache[k] = st;
        return st;
    }

    id<MTLRenderPipelineState> get_pso(
        const std::shared_ptr<CompiledShaderObj>& vs_c,
        const std::shared_ptr<CompiledShaderObj>& ps_c,
        const std::shared_ptr<VertexDeclObj>& vdecl,
        uint32_t up_stride,
        uint8_t instanced_mask) {

        PSOKey k{};
        k.vs_id = vs_c ? vs_c->obj_id : 0;
        k.ps_id = ps_c ? ps_c->obj_id : 0;
        k.vdecl_id = vdecl ? vdecl->id : 0;
        k.fvf = vdecl ? 0 : cur_fvf;
        bool srgb_write = (rs[194] != 0);
        for (int i = 0; i < 4; ++i) {
            if (!(active_rt_mask & (1u << i))) continue;
            auto s = get_surface(cur_rt_va[i]);
            if (s && textures.count(s->tex_id) && textures[s->tex_id]->mtl_tex && !textures[s->tex_id]->is_null_rt) {
                id<MTLTexture> att_tex = get_rt_texture(textures[s->tex_id], srgb_write);
                k.rt_fmt[i] = static_cast<uint16_t>(att_tex.pixelFormat);
            }
        }
        if (active_pass_has_ds) {
            auto ds = get_surface(cur_ds_va);
            if (ds && textures.count(ds->tex_id) && textures[ds->tex_id]->mtl_tex) {
                k.ds_fmt = static_cast<uint16_t>(textures[ds->tex_id]->mtl_tex.pixelFormat);
            }
        }
        k.blend_en   = rs[27] ? 1 : 0;
        k.src_blend  = static_cast<uint8_t>(rs[19] ? rs[19] : 2);
        k.dst_blend  = static_cast<uint8_t>(rs[20] ? rs[20] : 1);
        k.blend_op   = static_cast<uint8_t>(rs[171] ? rs[171] : 1);
        k.sep_alpha  = rs[206] ? 1 : 0;
        k.src_alpha  = static_cast<uint8_t>(rs[207] ? rs[207] : 2);
        k.dst_alpha  = static_cast<uint8_t>(rs[208] ? rs[208] : 1);
        k.alpha_op   = static_cast<uint8_t>(rs[209] ? rs[209] : 1);
        k.write_mask[0] = static_cast<uint8_t>(rs[168] & 0xFu);
        k.write_mask[1] = static_cast<uint8_t>(rs[190] & 0xFu);
        k.write_mask[2] = static_cast<uint8_t>(rs[191] & 0xFu);
        k.write_mask[3] = static_cast<uint8_t>(rs[192] & 0xFu);
        k.instanced_mask = instanced_mask;
        k.sample_count = std::max<uint8_t>(1, active_sample_count);
        for (int s = 0; s < 4; ++s) {
            k.strides[s] = (s == 0 && up_stride > 0) ? up_stride : streams[s].stride;
            k.step_rates[s] = ((instanced_mask & (1u << s)) != 0) ? std::max(1u, streams[s].freq & 0x3FFFFFFFu) : 1u;
        }
        if (!vdecl && cur_fvf != 0 && k.strides[0] == 0) {
            uint32_t fvf_off = 0;
            if (cur_fvf & 0x004) fvf_off += 16;
            else if (cur_fvf & 0x002) fvf_off += 12;
            if (cur_fvf & 0x010) fvf_off += 12;
            if (cur_fvf & 0x040) fvf_off += 4;
            if (cur_fvf & 0x080) fvf_off += 4;
            fvf_off += std::min<uint32_t>((cur_fvf & 0xF00u) >> 8, 8u) * 8u;
            k.strides[0] = fvf_off;
        }

        auto it = pso_cache.find(k);
        if (it != pso_cache.end()) return it->second;

        MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.rasterSampleCount = k.sample_count;
        id<MTLFunction> vfn = vs_c ? vs_c->wait_mtl_fn() : nil;
        id<MTLFunction> pfn = ps_c ? ps_c->wait_mtl_fn() : nil;
        pd.vertexFunction = vfn ? vfn : fallback_vs;
        pd.fragmentFunction = pfn ? pfn : fallback_ps;

        // Build MTLVertexDescriptor: vertex streams bound at Metal buffer slots 8..11 (slot 0 = constants!)
        MTLVertexDescriptor* vd = [MTLVertexDescriptor vertexDescriptor];
        bool stream_used[4] = {};
        if (vdecl) {
            for (const auto& e : vdecl->elems) {
                if (e.stream >= 4) continue;
                int attr = d3d_usage_to_metal_attr(e.usage, e.usage_index);
                if (attr < 0 || attr > 17) continue;
                vd.attributes[attr].format = d3d_decl_type(e.type);
                vd.attributes[attr].offset = e.offset;
                vd.attributes[attr].bufferIndex = 8 + e.stream;
                stream_used[e.stream] = true;
            }
        } else if (cur_fvf != 0) {
            uint32_t off = 0;
            if (cur_fvf & 0x004) { // XYZRHW
                vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = off; vd.attributes[0].bufferIndex = 8; off += 16;
            } else if (cur_fvf & 0x002) { // XYZ
                vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = off; vd.attributes[0].bufferIndex = 8; off += 12;
            }
            if (cur_fvf & 0x010) { // NORMAL
                vd.attributes[1].format = MTLVertexFormatFloat3; vd.attributes[1].offset = off; vd.attributes[1].bufferIndex = 8; off += 12;
            }
            if (cur_fvf & 0x040) { // DIFFUSE
                vd.attributes[4].format = MTLVertexFormatUChar4Normalized_BGRA; vd.attributes[4].offset = off; vd.attributes[4].bufferIndex = 8; off += 4;
            }
            if (cur_fvf & 0x080) { // SPECULAR
                vd.attributes[5].format = MTLVertexFormatUChar4Normalized_BGRA; vd.attributes[5].offset = off; vd.attributes[5].bufferIndex = 8; off += 4;
            }
            uint32_t ntex = (cur_fvf & 0xF00u) >> 8;
            for (uint32_t t = 0; t < ntex && t < 8; ++t) {
                vd.attributes[8 + t].format = MTLVertexFormatFloat2;
                vd.attributes[8 + t].offset = off;
                vd.attributes[8 + t].bufferIndex = 8;
                off += 8;
            }
            stream_used[0] = true;
            if (k.strides[0] == 0) k.strides[0] = off;
        }
        // Ensure every attribute required by VS has a valid binding (prevents Metal validation errors on partial streams)
        uint32_t req_mask = vs_c ? vs_c->tr.input_attr_mask : 0u;
        for (int a = 0; a <= 17; ++a) {
            if ((req_mask & (1u << a)) && vd.attributes[a].format == MTLVertexFormatInvalid) {
                vd.attributes[a].format = MTLVertexFormatFloat4;
                vd.attributes[a].offset = 0;
                vd.attributes[a].bufferIndex = 8;
                stream_used[0] = true;
            }
        }
        for (int s = 0; s < 4; ++s) {
            if (!stream_used[s]) continue;
            uint32_t st = k.strides[s] ? k.strides[s] : 16u;
            vd.layouts[8 + s].stride = st;
            bool is_inst = (instanced_mask & (1u << s)) != 0;
            vd.layouts[8 + s].stepFunction = is_inst ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            vd.layouts[8 + s].stepRate = is_inst ? k.step_rates[s] : 1u;
        }
        pd.vertexDescriptor = vd;

        auto is_blendable_fmt = [](MTLPixelFormat pf) -> bool {
            return pf != MTLPixelFormatR32Float &&
                   pf != MTLPixelFormatRG32Float &&
                   pf != MTLPixelFormatRGBA32Float &&
                   pf != MTLPixelFormatR32Uint &&
                   pf != MTLPixelFormatR32Sint;
        };
        for (int i = 0; i < 4; ++i) {
            if (k.rt_fmt[i] == 0) continue;
            MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[i];
            ca.pixelFormat = static_cast<MTLPixelFormat>(k.rt_fmt[i]);
            uint8_t wm = k.write_mask[i];
            MTLColorWriteMask mwm = MTLColorWriteMaskNone;
            if (wm & 1) mwm |= MTLColorWriteMaskRed;
            if (wm & 2) mwm |= MTLColorWriteMaskGreen;
            if (wm & 4) mwm |= MTLColorWriteMaskBlue;
            if (wm & 8) mwm |= MTLColorWriteMaskAlpha;
            ca.writeMask = mwm;
            // Apple Silicon forbids blendingEnabled=YES on 32-bit float RTs (e.g. MRT RT1 R32F depth)
            if (k.blend_en && mwm != MTLColorWriteMaskNone && is_blendable_fmt(ca.pixelFormat)) {
                ca.blendingEnabled = YES;
                ca.sourceRGBBlendFactor = d3d_blend(k.src_blend);
                ca.destinationRGBBlendFactor = d3d_blend(k.dst_blend);
                ca.rgbBlendOperation = d3d_blend_op(k.blend_op);
                ca.sourceAlphaBlendFactor = d3d_blend(k.sep_alpha ? k.src_alpha : k.src_blend);
                ca.destinationAlphaBlendFactor = d3d_blend(k.sep_alpha ? k.dst_alpha : k.dst_blend);
                ca.alphaBlendOperation = d3d_blend_op(k.sep_alpha ? k.alpha_op : k.blend_op);
            }
        }
        if (k.ds_fmt != 0) {
            MTLPixelFormat df = static_cast<MTLPixelFormat>(k.ds_fmt);
            pd.depthAttachmentPixelFormat = df;
            if (df == MTLPixelFormatDepth32Float_Stencil8) {
                pd.stencilAttachmentPixelFormat = df;
            }
        }

        char tag[48];
        std::snprintf(tag, sizeof(tag), "vs=%u ps=%u", k.vs_id, k.ps_id);
        id<MTLRenderPipelineState> pso = create_pso_with_archive(pd, tag);
        pso_cache[k] = pso;
        return pso;
    }

    id<MTLRenderPipelineState> get_blit_pso(MTLPixelFormat dst_fmt, bool with_gamma = false, uint32_t dst_samples = 1) {
        uint32_t key = static_cast<uint32_t>(dst_fmt) | (std::max(1u, dst_samples) << 16);
        auto& cache = with_gamma ? present_gamma_psos : blit_psos;
        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
        MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.rasterSampleCount = std::max(1u, dst_samples);
        pd.vertexFunction = blit_vs;
        pd.fragmentFunction = (with_gamma && present_gamma_ps) ? present_gamma_ps : blit_ps;
        pd.colorAttachments[0].pixelFormat = dst_fmt;
        id<MTLRenderPipelineState> pso = create_pso_with_archive(pd, with_gamma ? "present_gamma" : "blit");
        cache[key] = pso;
        return pso;
    }

    // mode: 0 = average resolve_msaa_ps, 1 = sample-0 resolve_msaa_point_ps, 2 = present_gamma_msaa_ps
    id<MTLRenderPipelineState> get_msaa_resolve_pso(MTLPixelFormat dst_fmt, uint32_t mode, uint32_t dst_samples = 1) {
        uint32_t key = static_cast<uint32_t>(dst_fmt) | (mode << 16) | (std::max(1u, dst_samples) << 20);
        auto it = msaa_resolve_psos.find(key);
        if (it != msaa_resolve_psos.end()) return it->second;
        MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.rasterSampleCount = std::max(1u, dst_samples);
        pd.vertexFunction = blit_vs;
        if (mode == 2 && present_gamma_msaa_ps) pd.fragmentFunction = present_gamma_msaa_ps;
        else if (mode == 1 && resolve_msaa_point_ps) pd.fragmentFunction = resolve_msaa_point_ps;
        else pd.fragmentFunction = resolve_msaa_ps;
        pd.colorAttachments[0].pixelFormat = dst_fmt;
        id<MTLRenderPipelineState> pso = create_pso_with_archive(pd, mode == 2 ? "present_gamma_msaa" : (mode == 1 ? "resolve_msaa_pt" : "resolve_msaa"));
        msaa_resolve_psos[key] = pso;
        return pso;
    }

    id<MTLRenderPipelineState> get_clear_pso(bool clear_col) {
        ClearPSOKey k{};
        bool srgb_write = (rs[194] != 0);
        for (int i = 0; i < 4; ++i) {
            if (!(active_rt_mask & (1u << i))) continue;
            auto s = get_surface(cur_rt_va[i]);
            if (s && textures.count(s->tex_id) && textures[s->tex_id]->mtl_tex && !textures[s->tex_id]->is_null_rt) {
                id<MTLTexture> att_tex = get_rt_texture(textures[s->tex_id], srgb_write);
                k.rt_fmt[i] = static_cast<uint16_t>(att_tex.pixelFormat);
            }
        }
        if (active_pass_has_ds) {
            auto ds = get_surface(cur_ds_va);
            if (ds && textures.count(ds->tex_id) && textures[ds->tex_id]->mtl_tex) {
                k.ds_fmt = static_cast<uint16_t>(textures[ds->tex_id]->mtl_tex.pixelFormat);
            }
        }
        k.clear_color = clear_col ? 1 : 0;
        k.sample_count = std::max<uint8_t>(1, active_sample_count);
        auto it = clear_psos.find(k);
        if (it != clear_psos.end()) return it->second;

        MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
        pd.rasterSampleCount = k.sample_count;
        pd.vertexFunction = clear_vs;
        pd.fragmentFunction = clear_ps;
        for (int i = 0; i < 4; ++i) {
            if (k.rt_fmt[i] == 0) continue;
            pd.colorAttachments[i].pixelFormat = static_cast<MTLPixelFormat>(k.rt_fmt[i]);
            pd.colorAttachments[i].writeMask = clear_col ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
        }
        if (k.ds_fmt != 0) {
            MTLPixelFormat df = static_cast<MTLPixelFormat>(k.ds_fmt);
            pd.depthAttachmentPixelFormat = df;
            if (df == MTLPixelFormatDepth32Float_Stencil8) {
                pd.stencilAttachmentPixelFormat = df;
            }
        }
        id<MTLRenderPipelineState> pso = create_pso_with_archive(pd, "clear");
        clear_psos[k] = pso;
        return pso;
    }

    id<MTLDepthStencilState> get_clear_depth_state(bool clear_z, bool clear_s) {
        uint8_t key = (clear_z ? 1u : 0u) | (clear_s ? 2u : 0u);
        auto it = clear_depth_states.find(key);
        if (it != clear_depth_states.end()) return it->second;
        MTLDepthStencilDescriptor* d = [[MTLDepthStencilDescriptor alloc] init];
        d.depthCompareFunction = MTLCompareFunctionAlways;
        d.depthWriteEnabled = clear_z ? YES : NO;
        if (clear_s) {
            MTLStencilDescriptor* sd = [[MTLStencilDescriptor alloc] init];
            sd.stencilCompareFunction = MTLCompareFunctionAlways;
            sd.stencilFailureOperation = MTLStencilOperationReplace;
            sd.depthFailureOperation = MTLStencilOperationReplace;
            sd.depthStencilPassOperation = MTLStencilOperationReplace;
            sd.readMask = 0xFF;
            sd.writeMask = 0xFF;
            d.frontFaceStencil = sd;
            d.backFaceStencil = sd;
        }
        id<MTLDepthStencilState> st = [dev newDepthStencilStateWithDescriptor:d];
        clear_depth_states[key] = st;
        return st;
    }

    void blit_texture(id<MTLTexture> src, uint32_t src_slice, uint32_t src_level,
                      float sx0, float sy0, float sw, float sh,
                      id<MTLTexture> dst, uint32_t dst_slice, uint32_t dst_level,
                      float dx0, float dy0, float dw, float dh,
                      bool linear, bool apply_gamma = false) {
        if (!dev || !src || !dst) return;
        end_render_pass();
        ensure_cmd_buf();
        if (!cmd_buf) return;

        bool use_gamma = apply_gamma && gamma_ramp_custom && gamma_lut_tex != nil;
        bool full_src_cover = (sx0 == 0.0f && sy0 == 0.0f && sw == 1.0f && sh == 1.0f);
        bool full_dst_cover = (dx0 <= 0.0f && dy0 <= 0.0f && (dx0 + dw) >= 1.0f && (dy0 + dh) >= 1.0f);

        if (src.sampleCount > 1) {
            uint32_t dst_w = std::max(1u, static_cast<uint32_t>(dst.width) >> dst_level);
            uint32_t dst_h = std::max(1u, static_cast<uint32_t>(dst.height) >> dst_level);
            // Fast path: native Apple GPU hardware MSAA resolve (zero fragment shader cost!)
            // Preserves src via MTLStoreActionStoreAndMultisampleResolve when formats/sizes match
            // and src has identity swizzle (Metal forbids non-identity swizzle on render pass attachments).
            MTLTextureSwizzleChannels swz = src.swizzle;
            bool ident_swz = (swz.red == MTLTextureSwizzleRed && swz.green == MTLTextureSwizzleGreen &&
                              swz.blue == MTLTextureSwizzleBlue && swz.alpha == MTLTextureSwizzleAlpha);
            if (dst.sampleCount == 1 && !use_gamma && linear && full_src_cover && full_dst_cover &&
                ident_swz && (src.usage & MTLTextureUsageRenderTarget) &&
                src.width == dst_w && src.height == dst_h &&
                src.pixelFormat == dst.pixelFormat &&
                is_mtl_format_msaa_resolvable(src.pixelFormat)) {
                MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = src;
                rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
                rpd.colorAttachments[0].resolveTexture = dst;
                rpd.colorAttachments[0].resolveSlice = dst_slice;
                rpd.colorAttachments[0].resolveLevel = dst_level;
                id<MTLRenderCommandEncoder> renc = [cmd_buf renderCommandEncoderWithDescriptor:rpd];
                [renc endEncoding];
                return;
            }
            if (!(dst.usage & MTLTextureUsageRenderTarget)) return;
            // Shader resolve path for R32Float (sample 0 to preserve depth+2.0 stencil encoding!),
            // POINT-filtered resolves, sub-rect/resized resolves, or custom gamma Present.
            uint32_t rmode = use_gamma ? 2u : ((!linear || is_mtl_float32_format(src.pixelFormat)) ? 1u : 0u);
            MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = dst;
            rpd.colorAttachments[0].slice = dst_slice;
            rpd.colorAttachments[0].level = dst_level;
            rpd.colorAttachments[0].loadAction = full_dst_cover ? MTLLoadActionDontCare : MTLLoadActionLoad;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> benc = [cmd_buf renderCommandEncoderWithDescriptor:rpd];
            id<MTLRenderPipelineState> pso = get_msaa_resolve_pso(dst.pixelFormat, rmode, static_cast<uint32_t>(dst.sampleCount));
            if (!benc || !pso) { if (benc) [benc endEncoding]; return; }
            [benc setRenderPipelineState:pso];
            float params[8] = { sx0, sy0, sw, sh, dx0, dy0, dw, dh };
            [benc setVertexBytes:params length:sizeof(params) atIndex:0];
            [benc setFragmentTexture:src atIndex:0];
            if (rmode == 2u) [benc setFragmentTexture:gamma_lut_tex atIndex:1];
            [benc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [benc endEncoding];
            return;
        }
        if (!(dst.usage & MTLTextureUsageRenderTarget)) return;

        id<MTLTexture> src_view = src;
        if (src_slice > 0 || src_level > 0 || src.textureType != MTLTextureType2D) {
            uint32_t safe_lvl = std::min<uint32_t>(src_level, static_cast<uint32_t>(src.mipmapLevelCount > 0 ? src.mipmapLevelCount - 1 : 0));
            uint32_t max_sl = (src.textureType == MTLTextureTypeCube) ? 5u : static_cast<uint32_t>(src.arrayLength > 0 ? src.arrayLength - 1 : 0);
            uint32_t safe_sl = std::min<uint32_t>(src_slice, max_sl);
            if (src.textureType == MTLTextureType2D || src.textureType == MTLTextureType2DArray || src.textureType == MTLTextureTypeCube) {
                id<MTLTexture> v = [src newTextureViewWithPixelFormat:src.pixelFormat
                                                          textureType:MTLTextureType2D
                                                               levels:NSMakeRange(safe_lvl, 1)
                                                               slices:NSMakeRange(safe_sl, 1)];
                if (v) src_view = v;
            }
        }

        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = dst;
        rpd.colorAttachments[0].slice = dst_slice;
        rpd.colorAttachments[0].level = dst_level;
        rpd.colorAttachments[0].loadAction = full_dst_cover ? MTLLoadActionDontCare : MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

        id<MTLRenderCommandEncoder> benc = [cmd_buf renderCommandEncoderWithDescriptor:rpd];
        id<MTLRenderPipelineState> pso = get_blit_pso(dst.pixelFormat, use_gamma, static_cast<uint32_t>(dst.sampleCount));
        if (!benc || !pso) { if (benc) [benc endEncoding]; return; }

        bool src_unfilterable = (!supports_float32_filtering && is_mtl_float32_format(src_view.pixelFormat)) ||
                                src_view.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
                                src_view.pixelFormat == MTLPixelFormatDepth32Float ||
                                src_view.pixelFormat == MTLPixelFormatDepth16Unorm;
        bool use_linear = linear && !src_unfilterable;

        [benc setRenderPipelineState:pso];
        float params[8] = { sx0, sy0, sw, sh, dx0, dy0, dw, dh };
        [benc setVertexBytes:params length:sizeof(params) atIndex:0];
        [benc setFragmentTexture:src_view atIndex:0];
        if (use_gamma) [benc setFragmentTexture:gamma_lut_tex atIndex:1];
        [benc setFragmentSamplerState:(use_linear ? linear_sampler : point_sampler) atIndex:0];
        [benc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [benc endEncoding];
    }

    bool prepare_draw(uint32_t up_stride, uint32_t& out_instance_count, uint32_t prim_type = 4u, bool is_indexed = false) {
        out_instance_count = 1;
        if (!begin_render_pass_if_needed()) return false;

        // Apply D3DRS_SCISSORTESTENABLE (rs[174]) early-out if scissor rect is completely empty
        MTLScissorRect desired_sc;
        if (rs[174]) {
            int32_t sx_i = std::clamp<int32_t>(scissor.l, 0, static_cast<int32_t>(active_rt_w));
            int32_t sy_i = std::clamp<int32_t>(scissor.t, 0, static_cast<int32_t>(active_rt_h));
            int32_t sr_i = std::clamp<int32_t>(scissor.r, sx_i, static_cast<int32_t>(active_rt_w));
            int32_t sb_i = std::clamp<int32_t>(scissor.b, sy_i, static_cast<int32_t>(active_rt_h));
            if (sr_i <= sx_i || sb_i <= sy_i) return false; // Completely clipped
            desired_sc = MTLScissorRect{static_cast<uint32_t>(sx_i), static_cast<uint32_t>(sy_i),
                                        static_cast<uint32_t>(sr_i - sx_i), static_cast<uint32_t>(sb_i - sy_i)};
        } else {
            desired_sc = MTLScissorRect{0, 0, active_rt_w, active_rt_h};
        }

        const bool track_perf = (perf_enabled || perf_dump_active);
        uint64_t enc_t0 = track_perf ? perf_now_ns() : 0ULL;

        const auto& vs_c = cur_vs_obj;
        const auto& ps_c = cur_ps_obj;

        // Check hardware instancing via SetStreamSourceFreq (D3DSTREAMSOURCE_INDEXEDDATA applies only to indexed draws)
        uint8_t inst_mask = 0;
        if (is_indexed && (streams[0].freq & 0x40000000u)) { // D3DSTREAMSOURCE_INDEXEDDATA
            out_instance_count = std::max(1u, streams[0].freq & 0x3FFFFFFFu);
            for (int s = 1; s < 4; ++s) {
                if (streams[s].freq & 0x80000000u) { // D3DSTREAMSOURCE_INSTANCEDATA
                    inst_mask |= (1u << s);
                }
            }
        }

        if (pso_dirty || !cached_pso || up_stride != cached_pso_up_stride || inst_mask != cached_pso_inst_mask) {
            cached_pso = get_pso(vs_c, ps_c, cur_vdecl_obj, up_stride, inst_mask);
            cached_pso_up_stride = up_stride;
            cached_pso_inst_mask = inst_mask;
            pso_dirty = false;
        }
        __unsafe_unretained id<MTLRenderPipelineState> pso = cached_pso;
        if (!pso) return false;
        if (pso != enc_pso) {
            [enc setRenderPipelineState:pso];
            enc_pso = pso;
            perf_win_pso_binds++;
        }

        if (ds_dirty || !cached_ds) {
            cached_ds = get_depth_stencil_state();
            ds_dirty = false;
        }
        __unsafe_unretained id<MTLDepthStencilState> ds = cached_ds;
        if (ds != enc_ds) {
            [enc setDepthStencilState:ds];
            enc_ds = ds;
            perf_win_ds_binds++;
        }

        uint32_t sref = rs[57] & 0xFFu;
        if (sref != enc_stencil_ref) {
            [enc setStencilReferenceValue:sref];
            enc_stencil_ref = sref;
        }

        // Apply D3DRS_BLENDFACTOR (rs[193], ARGB) only when changed
        uint32_t bf = rs[193];
        if (!enc_blend_factor_valid || bf != enc_blend_factor) {
            [enc setBlendColorRed:((bf >> 16) & 0xFFu) / 255.0f
                            green:((bf >>  8) & 0xFFu) / 255.0f
                             blue:((bf >>  0) & 0xFFu) / 255.0f
                            alpha:((bf >> 24) & 0xFFu) / 255.0f];
            enc_blend_factor = bf;
            enc_blend_factor_valid = true;
        }

        // Apply D3DRS_DEPTHBIAS (rs[195]) and D3DRS_SLOPESCALEDEPTHBIAS (rs[175]) only when changed
        float db = 0.0f, sb = 0.0f;
        std::memcpy(&db, &rs[195], 4);
        std::memcpy(&sb, &rs[175], 4);
        float scaled_db = (db != 0.0f) ? (db * (cur_ds_is_d16 ? 65535.0f : 16777215.0f)) : 0.0f;
        if (!enc_bias_valid || scaled_db != enc_depth_bias || sb != enc_slope_bias) {
            [enc setDepthBias:scaled_db slopeScale:sb clamp:0.0f];
            enc_depth_bias = scaled_db;
            enc_slope_bias = sb;
            enc_bias_valid = true;
        }

        // Apply D3DRS_FILLMODE (rs[8]: 2 = WIREFRAME, 3 = SOLID)
        uint32_t fm = (rs[8] == 2) ? 2u : 3u;
        if (fm != enc_fill_mode) {
            [enc setTriangleFillMode:(fm == 2u ? MTLTriangleFillModeLines : MTLTriangleFillModeFill)];
            enc_fill_mode = fm;
        }

        // Apply D3DRS_SCISSORTESTENABLE (rs[174]) mid-pass (desired_sc computed & empty-checked above)
        if (!enc_scissor_valid ||
            desired_sc.x != enc_scissor.x || desired_sc.y != enc_scissor.y ||
            desired_sc.width != enc_scissor.width || desired_sc.height != enc_scissor.height) {
            [enc setScissorRect:desired_sc];
            enc_scissor = desired_sc;
            enc_scissor_valid = true;
        }

        // Cull mode: D3DCULL_NONE=1, CW=2, CCW=3 (D3D9 default front face is CW)
        if (!enc_winding_set) {
            [enc setFrontFacingWinding:MTLWindingClockwise];
            enc_winding_set = true;
        }
        uint32_t cm = (rs[22] == 1) ? 1u : (rs[22] == 2 ? 2u : 3u);
        if (cm != enc_cull_mode) {
            if (cm == 1u) [enc setCullMode:MTLCullModeNone];
            else if (cm == 2u) [enc setCullMode:MTLCullModeFront];
            else [enc setCullMode:MTLCullModeBack];
            enc_cull_mode = cm;
        }

        // Upload ONLY the active VS float4 constant range (and skip completely when unchanged!)
        __unsafe_unretained id<MTLBuffer> cbuf = nil;
        uint16_t vs_regs = vs_c ? vs_c->max_const_reg : 16u;
        if (vs_const_dirty || vs_regs > enc_vs_const_regs) {
            uint32_t vs_bytes = static_cast<uint32_t>(vs_regs) * 16u;
            uint32_t coff = ring_alloc(vs_const_f, vs_bytes, cbuf);
            if (cbuf == enc_vs_const_buf) {
                [enc setVertexBufferOffset:coff atIndex:0];
            } else {
                [enc setVertexBuffer:cbuf offset:coff atIndex:0];
                enc_vs_const_buf = cbuf;
            }
            vs_const_dirty = false;
            enc_vs_const_regs = vs_regs;
            perf_win_const_bytes += vs_bytes;
            perf_win_const_uploads++;
        } else {
            perf_win_const_skips++;
        }

        // Upload BpVsState (D3DRS_POINTSIZE + D3D9 half-pixel center offset) only when changed
        uint32_t ps_bits = rs[154];
        float ps_val = 1.0f;
        if (ps_bits != 0x304D3241u && ps_bits != 0x314D3241u && ps_bits != 0x434F5441u) {
            std::memcpy(&ps_val, &ps_bits, 4);
            if (!std::isfinite(ps_val) || ps_val <= 0.0f || ps_val > 64.0f) ps_val = 1.0f;
        }
        float hx = (active_vp_w > 0.0f) ? (1.0f / active_vp_w) : 0.0f;
        float hy = (active_vp_h > 0.0f) ? (-1.0f / active_vp_h) : 0.0f;
        if (ps_val != enc_point_size || hx != enc_half_pix_x || hy != enc_half_pix_y) {
            struct VsState { float point_size; float half_pix_x; float half_pix_y; uint32_t pad; };
            VsState vst{ps_val, hx, hy, 0};
            [enc setVertexBytes:&vst length:sizeof(vst) atIndex:1];
            enc_point_size = ps_val;
            enc_half_pix_x = hx;
            enc_half_pix_y = hy;
        }

        // Upload ONLY the active PS float4 constant range (and skip completely when unchanged!)
        uint16_t ps_regs = ps_c ? ps_c->max_const_reg : 16u;
        if (ps_const_dirty || ps_regs > enc_ps_const_regs) {
            uint32_t ps_bytes = static_cast<uint32_t>(ps_regs) * 16u;
            uint32_t coff = ring_alloc(ps_const_f, ps_bytes, cbuf);
            if (cbuf == enc_ps_const_buf) {
                [enc setFragmentBufferOffset:coff atIndex:0];
            } else {
                [enc setFragmentBuffer:cbuf offset:coff atIndex:0];
                enc_ps_const_buf = cbuf;
            }
            ps_const_dirty = false;
            enc_ps_const_regs = ps_regs;
            perf_win_const_bytes += ps_bytes;
            perf_win_const_uploads++;
        } else {
            perf_win_const_skips++;
        }

        // Bind PS textures & samplers (zero map lookups, zero ARC churn, only bind when changed!) and build shadow_sampler_mask
        uint32_t shadow_mask = 0;
        uint32_t smask = ps_c ? ps_c->tr.sampler_mask : 0u;
        uint32_t m = smask;
        while (m) {
            int s = __builtin_ctz(m);
            m &= (m - 1u);
            const auto& t = cur_tex_obj[s];
            __unsafe_unretained id<MTLTexture> mt = (t && t->mtl_tex) ? get_sample_texture(t, ss[s][11] != 0) : nil;
            auto expected = ps_c->tr.sampler_kinds[s];
            bool is_depth_tex = false;
            if (!mt ||
                (expected == bp::d3d9::SamplerKind::Tex2D && mt.textureType != MTLTextureType2D) ||
                (expected == bp::d3d9::SamplerKind::TexCube && mt.textureType != MTLTextureTypeCube) ||
                (expected == bp::d3d9::SamplerKind::Tex3D && mt.textureType != MTLTextureType3D)) {
                mt = (expected == bp::d3d9::SamplerKind::TexCube) ? dummy_texcube
                   : (expected == bp::d3d9::SamplerKind::Tex3D ? dummy_tex3d : dummy_tex2d);
            } else if (t) {
                if (!t->bound_in_flight.load(std::memory_order_relaxed)) {
                    t->bound_in_flight.store(true, std::memory_order_relaxed);
                }
                if (t->is_depth) {
                    // D3DFMT_INTZ returns raw depth even on tex2Dproj (never triggers hardware shadow PCF)
                    if (t->d3d_fmt != D3DFMT_INTZ) shadow_mask |= (1u << s);
                    is_depth_tex = true;
                }
            }
            if (mt != enc_ps_tex[s]) {
                [enc setFragmentTexture:mt atIndex:s];
                enc_ps_tex[s] = mt;
                perf_win_tex_binds++;
            }
            bool force_nearest = is_depth_tex || (!supports_float32_filtering && mt && is_mtl_float32_format(mt.pixelFormat));
            int di = force_nearest ? 1 : 0;
            if (smp_dirty_mask & (1u << s)) {
                cached_smp[s][0] = nil;
                cached_smp[s][1] = nil;
                smp_dirty_mask &= static_cast<uint16_t>(~(1u << s));
            }
            if (!cached_smp[s][di]) {
                cached_smp[s][di] = get_sampler_state(s, force_nearest);
            }
            __unsafe_unretained id<MTLSamplerState> smp = cached_smp[s][di];
            if (smp != enc_ps_smp[s]) {
                [enc setFragmentSamplerState:smp atIndex:s];
                enc_ps_smp[s] = smp;
            }
        }

        // Bind VS textures if any
        uint32_t vsmask = vs_c ? vs_c->tr.sampler_mask : 0u;
        while (vsmask) {
            int s = __builtin_ctz(vsmask);
            vsmask &= (vsmask - 1u);
            const auto& t = cur_tex_obj[s];
            __unsafe_unretained id<MTLTexture> mt = (t && t->mtl_tex) ? get_sample_texture(t, false) : dummy_tex2d;
            bool vs_fn = (!supports_float32_filtering && mt && is_mtl_float32_format(mt.pixelFormat));
            [enc setVertexTexture:mt atIndex:s];
            [enc setVertexSamplerState:get_sampler_state(s, vs_fn) atIndex:s];
        }

        // Upload BpPsState (alpha test + shadow sampler mask + point_sprite + per-stage D3DSAMP_MIPMAPLODBIAS) only when dirty
        uint32_t want_pt_sprite = (rs[155] != 0 && prim_type == 1u) ? 1u : 0u;
        if (!enc_ps_state_valid || ps_state_dirty || shadow_mask != enc_ps_state.shadow_mask || want_pt_sprite != enc_ps_state.point_sprite) {
            PsState pst{};
            pst.alpha_func = rs[15] ? (rs[25] ? rs[25] : 8u) : 0u;
            pst.alpha_ref = static_cast<float>(rs[24] & 0xFFu) / 255.0f;
            pst.shadow_mask = shadow_mask;
            pst.point_sprite = want_pt_sprite;
            for (int s = 0; s < 16; ++s) {
                if (ss[s][8] == 0) continue;
                float lb = 0.0f;
                std::memcpy(&lb, &ss[s][8], 4);
                if (std::isfinite(lb)) pst.lod_bias[s] = std::clamp(lb, -15.0f, 15.0f);
            }
            if (!enc_ps_state_valid || std::memcmp(&pst, &enc_ps_state, sizeof(PsState)) != 0) {
                [enc setFragmentBytes:&pst length:sizeof(pst) atIndex:1];
                enc_ps_state = pst;
                enc_ps_state_valid = true;
            }
            ps_state_dirty = false;
        }

        // Bind bound vertex buffers (slots 8..11, zero map lookups, zero ARC churn!) unless UP draw overrides slot 8
        if (up_stride == 0) {
            for (int s = 0; s < 4; ++s) {
                const auto& vb = cur_vb_obj[s];
                if (!vb || !vb->mtl_buf) continue;
                vb->dynamic_bound = true;
                __unsafe_unretained id<MTLBuffer> mb = vb->mtl_buf;
                uint32_t off = streams[s].offset;
                if (mb != enc_vb[s]) {
                    [enc setVertexBuffer:mb offset:off atIndex:8 + s];
                    enc_vb[s] = mb;
                    enc_vb_off[s] = off;
                } else if (off != enc_vb_off[s]) {
                    [enc setVertexBufferOffset:off atIndex:8 + s];
                    enc_vb_off[s] = off;
                }
            }
        }
        draw_count++;
        perf_win_draws++;
        if (track_perf) perf_win_encode_ns += (perf_now_ns() - enc_t0);
        return true;
    }

    static bool d3d_prim_to_mtl(uint32_t pt, uint32_t prim_count, MTLPrimitiveType& out_type, uint32_t& out_verts) {
        switch (pt) {
            case 1: out_type = MTLPrimitiveTypePoint;         out_verts = prim_count; return true;
            case 2: out_type = MTLPrimitiveTypeLine;          out_verts = prim_count * 2u; return true;
            case 3: out_type = MTLPrimitiveTypeLineStrip;     out_verts = prim_count + 1u; return true;
            case 4: out_type = MTLPrimitiveTypeTriangle;      out_verts = prim_count * 3u; return true;
            case 5: out_type = MTLPrimitiveTypeTriangleStrip; out_verts = prim_count + 2u; return true;
            default: return false;
        }
    }

    // Upload a locked surface/texture region from guest staging buffer to MTLTexture
    void upload_texture_staging(const std::shared_ptr<TextureObj>& t, uint32_t slice, uint32_t level) {
        if (!t || !t->mtl_tex) return;
        std::vector<uint8_t> upload_buf;
        uint32_t ux = 0, uy = 0, uw = 1, uh = 1;
        uint32_t bpr = 0, bpi = 0;
        bool use_gpu_blit = false;
        bool autogen_mips = false;
        {
            std::lock_guard<std::mutex> slk(t->staging_mtx);
            uint32_t key = (slice << 8) | level;
            auto it = t->staging.find(key);
            if (it == t->staging.end() || !it->second.guest_va) return;
            auto& st = it->second;
            st.locked = false;
            // Only skip upload for genuine read-only locks of GetRenderTargetData readback surfaces.
            // Burnout Paradise passes D3DLOCK_NOSYSLOCK | D3DLOCK_READONLY (0x810) when populating
            // UI/frontend DXT5 textures (e.g. loading screen / APT atlases) and writes pixels anyway!
            if (st.read_only && st.from_rt_readback) {
                st.read_only = false;
                return;
            }
            st.read_only = false;
            st.from_rt_readback = false;

            uint32_t w = std::max(1u, t->width >> level);
            uint32_t h = std::max(1u, t->height >> level);
            uint32_t d = (t->kind == 2) ? std::max(1u, t->depth >> level) : 1u;
            const uint8_t* src = g_mem + st.guest_va;

            // Convert 16-bit / 24-bit legacy formats to BGRA8 if needed
            std::vector<uint8_t> conv;
            bpr = st.pitch;
            bpi = st.slice_pitch;
            if (t->d3d_fmt == D3DFMT_R5G6B5 || t->d3d_fmt == D3DFMT_A1R5G5B5 ||
                t->d3d_fmt == D3DFMT_X1R5G5B5 || t->d3d_fmt == D3DFMT_A4R4G4B4 || t->d3d_fmt == D3DFMT_R8G8B8) {
                conv.resize(w * h * d * 4u);
                for (uint32_t z = 0; z < d; ++z) {
                    for (uint32_t y = 0; y < h; ++y) {
                        const uint8_t* row = src + z * st.slice_pitch + y * st.pitch;
                        uint8_t* dst = conv.data() + (z * h + y) * w * 4u;
                        for (uint32_t x = 0; x < w; ++x) {
                            uint8_t r = 0, g = 0, b = 0, a = 255;
                            if (t->d3d_fmt == D3DFMT_R5G6B5) {
                                uint16_t p = row[x * 2] | (row[x * 2 + 1] << 8);
                                r = ((p >> 11) & 31) * 255 / 31;
                                g = ((p >> 5) & 63) * 255 / 63;
                                b = (p & 31) * 255 / 31;
                            } else if (t->d3d_fmt == D3DFMT_A1R5G5B5 || t->d3d_fmt == D3DFMT_X1R5G5B5) {
                                uint16_t p = row[x * 2] | (row[x * 2 + 1] << 8);
                                a = (t->d3d_fmt == D3DFMT_A1R5G5B5) ? ((p & 0x8000) ? 255 : 0) : 255;
                                r = ((p >> 10) & 31) * 255 / 31;
                                g = ((p >> 5) & 31) * 255 / 31;
                                b = (p & 31) * 255 / 31;
                            } else if (t->d3d_fmt == D3DFMT_A4R4G4B4) {
                                uint16_t p = row[x * 2] | (row[x * 2 + 1] << 8);
                                a = ((p >> 12) & 15) * 17;
                                r = ((p >> 8) & 15) * 17;
                                g = ((p >> 4) & 15) * 17;
                                b = (p & 15) * 17;
                            } else { // R8G8B8
                                b = row[x * 3 + 0]; g = row[x * 3 + 1]; r = row[x * 3 + 2];
                            }
                            dst[x * 4 + 0] = b; dst[x * 4 + 1] = g; dst[x * 4 + 2] = r; dst[x * 4 + 3] = a;
                        }
                    }
                }
                src = conv.data();
                bpr = w * 4u;
                bpi = w * h * 4u;
            }

            ux = 0; uy = 0; uw = w; uh = h;
            const uint8_t* region_src = src;
            uint32_t region_bpr = bpr;
            uint32_t region_bpi = bpi;
            if (t->kind != 2 && st.has_rect && !is_compressed_format(t->d3d_fmt)) {
                uint32_t rx = std::min(st.rx, w);
                uint32_t ry = std::min(st.ry, h);
                uint32_t rw = std::min(st.rw, w - rx);
                uint32_t rh = std::min(st.rh, h - ry);
                if (rw > 0 && rh > 0 && (rx != 0 || ry != 0 || rw != w || rh != h)) {
                    uint32_t bpp = w ? (bpr / w) : 4u;
                    ux = rx; uy = ry; uw = rw; uh = rh;
                    region_src = src + ry * bpr + rx * bpp;
                    region_bpi = bpr * rh;
                }
            }
            st.has_rect = false;

            autogen_mips = ((t->usage & 0x400u) != 0) && level == 0 && t->levels > 1 &&
                           !is_compressed_format(t->d3d_fmt) && !t->is_depth &&
                           can_mtl_generate_mipmaps(t->mtl_tex.pixelFormat);

            // Use GPU-timeline-ordered MTLBlitCommandEncoder staging for dynamic, Private, or already-bound
            // textures so CPU LockRect/UnlockRect NEVER races with in-flight GPU draws (webcam/UI/Bink)!
            bool is_dynamic_or_bound = ((t->usage & 0x200u) != 0) ||
                                       t->bound_in_flight.load(std::memory_order_relaxed) ||
                                       (t->mtl_tex.storageMode == MTLStorageModePrivate);
            uint32_t copy_bytes = (t->kind != 2) ? (region_bpr * d3d_format_slice_height(t->d3d_fmt, uh)) : 0u;
            if (t->kind != 2 && is_dynamic_or_bound && copy_bytes > 0) {
                use_gpu_blit = true;
                bpr = region_bpr;
                bpi = copy_bytes;
                upload_buf.resize(copy_bytes);
                if (ux == 0 && uw == w) {
                    std::memcpy(upload_buf.data(), region_src, copy_bytes);
                } else {
                    uint32_t bpp = w ? (region_bpr / w) : 4u;
                    uint32_t row_bytes = uw * bpp;
                    bpr = row_bytes;
                    bpi = row_bytes * uh;
                    upload_buf.resize(bpi);
                    for (uint32_t r = 0; r < uh; ++r) {
                        std::memcpy(upload_buf.data() + r * row_bytes, region_src + r * region_bpr, row_bytes);
                    }
                }
            } else if (t->mtl_tex.storageMode != MTLStorageModePrivate) {
                if (t->kind == 2) {
                    [t->mtl_tex replaceRegion:MTLRegionMake3D(0, 0, 0, w, h, d)
                                  mipmapLevel:level
                                        slice:0
                                    withBytes:src
                                  bytesPerRow:bpr
                                bytesPerImage:bpi];
                } else {
                    [t->mtl_tex replaceRegion:MTLRegionMake2D(ux, uy, uw, uh)
                                  mipmapLevel:level
                                        slice:slice
                                    withBytes:region_src
                                  bytesPerRow:region_bpr
                                bytesPerImage:region_bpi];
                }
            }
            // Free 32-bit guest staging memory after uploading static non-SYSTEMMEM textures!
            // (Dynamic/SYSTEMMEM textures retain staging; re-locking a static texture re-allocates lazily.)
            if ((t->usage & 0x200u) == 0 && t->pool != 2u && st.guest_va) {
                GuestMemory::instance().heap_free(st.guest_va);
                st.guest_va = 0;
                st.size = 0;
            }
            if (level < 32u) {
                t->uploaded_mip_mask.fetch_or(1u << level, std::memory_order_relaxed);
            }
            if (autogen_mips && t->levels > 1 && t->levels <= 32u) {
                t->uploaded_mip_mask.fetch_or((1u << t->levels) - 1u, std::memory_order_relaxed);
            }
        }

        if (use_gpu_blit || autogen_mips) {
            std::lock_guard<std::mutex> lk(mtx);
            if (dev && t->mtl_tex) {
                end_render_pass();
                ensure_cmd_buf();
                if (cmd_buf) {
                    id<MTLBlitCommandEncoder> bl = [cmd_buf blitCommandEncoder];
                    if (use_gpu_blit && !upload_buf.empty()) {
                        __unsafe_unretained id<MTLBuffer> sbuf = nil;
                        uint32_t soff = ring_alloc(upload_buf.data(), static_cast<uint32_t>(upload_buf.size()), sbuf);
                        if (sbuf) {
                            [bl copyFromBuffer:sbuf
                                  sourceOffset:soff
                             sourceBytesPerRow:bpr
                           sourceBytesPerImage:bpi
                                    sourceSize:MTLSizeMake(uw, uh, 1)
                                     toTexture:t->mtl_tex
                              destinationSlice:slice
                              destinationLevel:level
                             destinationOrigin:MTLOriginMake(ux, uy, 0)];
                        }
                    }
                    if (autogen_mips) {
                        [bl generateMipmapsForTexture:t->mtl_tex];
                    }
                    [bl endEncoding];
                }
            }
        }
    }

    uint32_t get_or_create_surface_for_tex(const std::shared_ptr<TextureObj>& t, uint32_t slice, uint32_t level) {
        uint32_t key = (slice << 8) | level;
        auto it = t->surf_vas.find(key);
        if (it != t->surf_vas.end()) {
            if (auto s = get_surface(it->second)) {
                s->ref_count++;
                if (t->kind != 3) t->ref_count++;
            }
            return it->second;
        }
        auto s = std::make_shared<SurfaceObj>();
        s->id = next_id++;
        s->tex_id = t->obj_id;
        s->slice = slice;
        s->level = level;
        s->width = std::max(1u, t->width >> level);
        s->height = std::max(1u, t->height >> level);
        s->d3d_fmt = t->d3d_fmt;
        s->sample_count = t->sample_count;
        surfaces[s->id] = s;
        if (t->kind != 3) t->ref_count++;
        uint32_t va = alloc_com_obj(vt_surface, s->id);
        t->surf_vas[key] = va;
        return va;
    }

    void inspect_record_anomaly(const std::string& kind, const std::string& detail) {
        auto& entry = inspect_anomalies[kind];
        if (entry.first == 0) entry.second = detail;
        entry.first++;
    }

    void inspect_begin_frame(uint64_t fnum) {
        std::string base = VFS::instance().save_root();
        if (base.empty()) base = "/tmp/BurnoutParadise";
        inspect_dir = base + "/FrameDumps/frame_" + std::to_string(fnum);
        std::error_code ec;
        std::filesystem::create_directories(inspect_dir, ec);
        std::string log_path = inspect_dir + "/draws.txt";
        inspect_fp = std::fopen(log_path.c_str(), "w");
        inspect_active = (inspect_fp != nullptr);
        inspect_frame_num = fnum;
        inspect_draw_idx = 0;
        inspect_pass_idx = 0;
        inspect_draws_in_pass = 0;
        inspect_anomalies.clear();
        if (inspect_fp) {
            std::fprintf(inspect_fp,
                         "=== Burnout Paradise Live Frame Inspector: frame #%llu (backbuffer %ux%u, MSAA=%ux) ===\n",
                         static_cast<unsigned long long>(fnum), bb_width, bb_height, bb_sample_count);
        }
    }

    void inspect_snapshot_rt0(const char* tag) {
        if (!inspect_active || !inspect_fp || inspect_draws_in_pass == 0 || inspect_pass_idx >= 24) {
            inspect_draws_in_pass = 0;
            return;
        }
        auto s0 = get_surface(cur_rt_va[0]);
        auto t0 = (s0 && textures.count(s0->tex_id)) ? textures[s0->tex_id] : nullptr;
        auto ds = get_surface(cur_ds_va);
        auto dt = (ds && textures.count(ds->tex_id)) ? textures[ds->tex_id] : nullptr;
        bool use_ds = (!t0 || !t0->mtl_tex || t0->is_null_rt || t0->is_depth);
        auto snap_s = use_ds ? ds : s0;
        auto snap_t = use_ds ? dt : t0;
        if (!snap_s || !snap_t || !snap_t->mtl_tex) { inspect_draws_in_pass = 0; return; }
        end_render_pass();
        if (cmd_buf) {
            [cmd_buf commit];
            [cmd_buf waitUntilCompleted];
            cmd_buf = nil;
        }
        char fname[256];
        std::snprintf(fname, sizeof(fname), "pass_%02u_%s_tex%u_%ux%u_%s.png",
                      inspect_pass_idx, use_ds ? "ds" : tag, snap_t->obj_id,
                      snap_s->width, snap_s->height, d3d_fmt_name(snap_t->d3d_fmt));
        std::string full_path = inspect_dir + "/" + fname;
        bool saved = save_mtl_texture_png(dev, queue, snap_t->mtl_tex, snap_s->slice, snap_s->level, full_path,
                                          blit_vs, resolve_msaa_ps, resolve_msaa_point_ps, resolve_depth_msaa_ps);
        std::fprintf(inspect_fp, "  >> [SNAPSHOT #%02u] %s (%u draws in pass, saved=%d)\n",
                     inspect_pass_idx, fname, inspect_draws_in_pass, saved ? 1 : 0);
        inspect_pass_idx++;
        inspect_draws_in_pass = 0;
    }

    void inspect_log_draw(const char* api, uint32_t pt, uint32_t prim_count, uint32_t inst) {
        if (!inspect_active || !inspect_fp) return;
        std::shared_ptr<CompiledShaderObj> vs_c, ps_c;
        if (cur_vs_va) {
            auto it = shader_handles.find(get_com_id(cur_vs_va));
            if (it != shader_handles.end() && compiled_shaders.count(it->second->compiled_id)) {
                vs_c = compiled_shaders[it->second->compiled_id];
            }
        }
        if (cur_ps_va) {
            auto it = shader_handles.find(get_com_id(cur_ps_va));
            if (it != shader_handles.end() && compiled_shaders.count(it->second->compiled_id)) {
                ps_c = compiled_shaders[it->second->compiled_id];
            }
        }
        auto s0 = get_surface(cur_rt_va[0]);
        auto t0 = (s0 && textures.count(s0->tex_id)) ? textures[s0->tex_id] : nullptr;
        auto ds = get_surface(cur_ds_va);
        auto dt = (ds && textures.count(ds->tex_id)) ? textures[ds->tex_id] : nullptr;

        float ps_val = 1.0f;
        uint32_t ps_bits = rs[154];
        if (ps_bits != 0x304D3241u && ps_bits != 0x314D3241u && ps_bits != 0x434F5441u) {
            std::memcpy(&ps_val, &ps_bits, 4);
            if (!std::isfinite(ps_val) || ps_val <= 0.0f || ps_val > 64.0f) ps_val = 1.0f;
        }
        uint32_t d_idx = inspect_draw_idx++;
        inspect_draws_in_pass++;
        std::fprintf(inspect_fp,
                     "#%04u %s(%s, prims=%u, inst=%u) RT0=%s(t%u %ux%u %s%s ms=%u) DS=%s(t%u %ux%u %s ms=%u) VP=(%u,%u,%u,%u)\n",
                     d_idx, api, d3d_prim_name(pt), prim_count, inst,
                     (t0 && t0->obj_id == bb_tex_id) ? "BB" : "RT",
                     t0 ? t0->obj_id : 0u, s0 ? s0->width : 0u, s0 ? s0->height : 0u,
                     t0 ? d3d_fmt_name(t0->d3d_fmt) : "NONE", rs[194] ? "+sRGB" : "",
                     t0 ? t0->sample_count : 0u,
                     dt ? "DS" : "-", dt ? dt->obj_id : 0u, ds ? ds->width : 0u, ds ? ds->height : 0u,
                     dt ? d3d_fmt_name(dt->d3d_fmt) : "NONE", dt ? dt->sample_count : 0u,
                     vp.x, vp.y, vp.w, vp.h);
        float db_v = 0.0f, sb_v = 0.0f;
        std::memcpy(&db_v, &rs[195], 4);
        std::memcpy(&sb_v, &rs[175], 4);
        std::fprintf(inspect_fp,
                     "      VS=#%u %s | PS=#%u %s | Z=%u/%u/%u BLEND=%u(%u,%u) CULL=%u AT=%u/%u SRGB=%u PSIZE=%.2f DB=%.6f SB=%.3f\n",
                     vs_c ? vs_c->obj_id : 0u, vs_c ? vs_c->debug_label.c_str() : "<FALLBACK_VS>",
                     ps_c ? ps_c->obj_id : 0u, ps_c ? ps_c->debug_label.c_str() : "<FALLBACK_PS>",
                     rs[7], rs[14], rs[23], rs[27], rs[19], rs[20], rs[22], rs[15], rs[24] & 0xFFu, rs[194], ps_val, db_v, sb_v);
        if (ps_c && ps_c->debug_label.find("shadowMapSamplerHighDetail") != std::string::npos &&
            ps_c->debug_label.find("detailMapSampler") != std::string::npos) {
            std::fprintf(inspect_fp,
                         "      CSM: c0=(%.3f, %.3f, %.3f, %.3f) c1=(%.3f, %.3f, %.3f, %.3f)\n",
                         ps_const_f[0], ps_const_f[1], ps_const_f[2], ps_const_f[3],
                         ps_const_f[4], ps_const_f[5], ps_const_f[6], ps_const_f[7]);
        }

        // Automated anomaly checks
        if (!vs_c || !ps_c || !vs_c->wait_mtl_fn() || !ps_c->wait_mtl_fn()) {
            inspect_record_anomaly("FALLBACK_SHADER",
                                   "draw #" + std::to_string(d_idx) + " vs=" + (vs_c ? vs_c->debug_label : "null") +
                                   " ps=" + (ps_c ? ps_c->debug_label : "null"));
        }
        if (pt == 1) {
            inspect_record_anomaly("POINTLIST_DRAW",
                                   "draw #" + std::to_string(d_idx) + " prims=" + std::to_string(prim_count) +
                                   " psize=" + std::to_string(ps_val) + " vs=" + (vs_c ? vs_c->debug_label : "null"));
        }
        if (s0 && t0 && !t0->is_null_rt && (s0->width < bb_width || s0->height < bb_height)) {
            inspect_record_anomaly("SUB_NATIVE_RT",
                                   "draw #" + std::to_string(d_idx) + " RT0=" + std::to_string(s0->width) + "x" +
                                   std::to_string(s0->height) + " (" + d3d_fmt_name(t0->d3d_fmt) + ") ps=" +
                                   (ps_c ? ps_c->debug_label : "null"));
        }

        uint32_t smask = ps_c ? ps_c->tr.sampler_mask : 0u;
        for (int s = 0; s < 16; ++s) {
            if (!(smask & (1u << s))) continue;
            auto tex = get_texture(cur_tex_va[s]);
            auto expected = ps_c->tr.sampler_kinds[s];
            float lb = 0.0f;
            std::memcpy(&lb, &ss[s][8], 4);
            if (!std::isfinite(lb)) lb = 0.0f;
            bool unbound = (!tex || !tex->mtl_tex ||
                            (expected == bp::d3d9::SamplerKind::Tex2D && tex->mtl_tex.textureType != MTLTextureType2D) ||
                            (expected == bp::d3d9::SamplerKind::TexCube && tex->mtl_tex.textureType != MTLTextureTypeCube) ||
                            (expected == bp::d3d9::SamplerKind::Tex3D && tex->mtl_tex.textureType != MTLTextureType3D));
            uint32_t mag_f = ss[s][5] ? ss[s][5] : 2u;
            uint32_t min_f = ss[s][6] ? ss[s][6] : 2u;
            uint32_t mip_f = ss[s][7];
            uint32_t max_mip = ss[s][9];
            uint32_t aniso = std::clamp<uint32_t>(ss[s][10], 1u, 16u);
            uint32_t up_mask = tex ? tex->uploaded_mip_mask.load(std::memory_order_relaxed) : 0u;
            std::fprintf(inspect_fp,
                         "      s%d: %s tex#%u %ux%ux%u mips=%u(up=0x%X) %s addr=(%s,%s,%s) filt=(%s,%s,%s) aniso=%u maxmip=%u bias=%.2f\n",
                         s, unbound ? "UNBOUND!" : (tex->is_depth ? "DEPTH" : "TEX"),
                         tex ? tex->obj_id : 0u,
                         tex ? tex->width : 0u, tex ? tex->height : 0u, tex ? tex->depth : 0u,
                         tex ? tex->levels : 0u, up_mask, tex ? d3d_fmt_name(tex->d3d_fmt) : "NONE",
                         d3d_addr_name(ss[s][1] ? ss[s][1] : 1u),
                         d3d_addr_name(ss[s][2] ? ss[s][2] : 1u),
                         d3d_addr_name(ss[s][3] ? ss[s][3] : 1u),
                         d3d_filt_name(mag_f), d3d_filt_name(min_f), d3d_filt_name(mip_f),
                         aniso, max_mip, lb);
            if (!unbound && !tex->is_depth && !(tex->usage & 1u) && tex->levels > 1 && tex->levels <= 16u) {
                uint32_t expect = (1u << tex->levels) - 1u;
                if ((up_mask & expect) != expect) {
                    inspect_record_anomaly("PARTIAL_MIP_UPLOAD",
                                           "draw #" + std::to_string(d_idx) + " s" + std::to_string(s) +
                                           " tex#" + std::to_string(tex->obj_id) + " mips=" + std::to_string(tex->levels) +
                                           " up_mask=" + std::to_string(up_mask) +
                                           " ps=" + (ps_c ? ps_c->debug_label : "null"));
                }
            }
            if (unbound) {
                inspect_record_anomaly("UNBOUND_SAMPLER",
                                       "draw #" + std::to_string(d_idx) + " s" + std::to_string(s) +
                                       " ps=" + (ps_c ? ps_c->debug_label : "null"));
            } else {
                if (max_mip > 0) {
                    inspect_record_anomaly("NONZERO_MAXMIPLEVEL",
                                           "draw #" + std::to_string(d_idx) + " s" + std::to_string(s) +
                                           " maxmip=" + std::to_string(max_mip) + " tex#" + std::to_string(tex->obj_id) +
                                           " ps=" + (ps_c ? ps_c->debug_label : "null"));
                }
                if (!tex->is_depth && (mag_f == 1 || min_f == 1)) {
                    inspect_record_anomaly("POINT_FILTERED_COLOR",
                                           "draw #" + std::to_string(d_idx) + " s" + std::to_string(s) +
                                           " tex#" + std::to_string(tex->obj_id) + " (" +
                                           std::to_string(tex->width) + "x" + std::to_string(tex->height) +
                                           " " + d3d_fmt_name(tex->d3d_fmt) + ") ps=" +
                                           (ps_c ? ps_c->debug_label : "null"));
                }
                if (std::fabs(lb) > 0.5f) {
                    inspect_record_anomaly("LARGE_LOD_BIAS",
                                           "draw #" + std::to_string(d_idx) + " s" + std::to_string(s) +
                                           " bias=" + std::to_string(lb) + " ps=" +
                                           (ps_c ? ps_c->debug_label : "null"));
                }
            }
        }
    }

    void inspect_finish_frame() {
        if (!inspect_active || !inspect_fp) return;
        if (dev && textures.count(bb_tex_id) && textures[bb_tex_id]->mtl_tex) {
            auto bb = textures[bb_tex_id];
            char fname[128];
            std::snprintf(fname, sizeof(fname), "final_backbuffer_%ux%u.png", bb->width, bb->height);
            bool saved = save_mtl_texture_png(dev, queue, bb->mtl_tex, 0, 0, inspect_dir + "/" + fname,
                                              blit_vs, resolve_msaa_ps, resolve_msaa_point_ps, resolve_depth_msaa_ps);
            std::fprintf(inspect_fp, "\n=== FINAL BACKBUFFER: %s (saved=%d) ===\n", fname, saved ? 1 : 0);
        }
        std::fprintf(inspect_fp, "\n=== AUTOMATED PARITY ANOMALY REPORT (%zu categories) ===\n",
                     inspect_anomalies.size());
        if (inspect_anomalies.empty()) {
            std::fprintf(inspect_fp, "  (none)\n");
        } else {
            for (const auto& [kind, info] : inspect_anomalies) {
                std::fprintf(inspect_fp, "  [%s] count=%u | first: %s\n",
                             kind.c_str(), info.first, info.second.c_str());
            }
        }
        std::fclose(inspect_fp);
        inspect_fp = nullptr;
        inspect_active = false;
        std::fprintf(stderr,
                     "[D3D9/Inspector] Saved live frame #%llu (%u draws, %u RT PNGs, %zu anomaly categories) -> %s\n",
                     static_cast<unsigned long long>(inspect_frame_num),
                     inspect_draw_idx, inspect_pass_idx, inspect_anomalies.size(), inspect_dir.c_str());
    }

    uint32_t lock_tex_rect(const std::shared_ptr<TextureObj>& t, uint32_t slice, uint32_t level,
                           uint32_t locked_rect_va, uint32_t rect_va = 0, uint32_t flags = 0) {
        if (!t || !locked_rect_va) return D3DERR_INVALIDCALL;
        std::lock_guard<std::mutex> slk(t->staging_mtx);
        uint32_t key = (slice << 8) | level;
        auto& st = t->staging[key];
        uint32_t w = std::max(1u, t->width >> level);
        uint32_t h = std::max(1u, t->height >> level);
        uint32_t d = (t->kind == 2) ? std::max(1u, t->depth >> level) : 1u;
        if (!st.guest_va) {
            st.pitch = d3d_format_pitch(t->d3d_fmt, w);
            st.slice_pitch = st.pitch * d3d_format_slice_height(t->d3d_fmt, h);
            st.size = std::max(16u, st.slice_pitch * d);
            st.guest_va = GuestMemory::instance().heap_alloc(st.size, true);
        }
        st.locked = true;
        st.read_only = (flags & 0x10u) != 0; // D3DLOCK_READONLY
        st.has_rect = false;
        uint32_t byte_off = 0;
        if (rect_va) {
            uint32_t rx = mem_r32(rect_va + 0);
            uint32_t ry = mem_r32(rect_va + 4);
            uint32_t rr = mem_r32(rect_va + 8);
            uint32_t rb = mem_r32(rect_va + 12);
            if (rr > rx && rb > ry) {
                st.has_rect = true;
                st.rx = rx; st.ry = ry;
                st.rw = rr - rx; st.rh = rb - ry;
            }
            if (is_compressed_format(t->d3d_fmt)) {
                uint32_t bsz = (t->d3d_fmt == D3DFMT_DXT1 || t->d3d_fmt == D3DFMT_ATI1) ? 8u : 16u;
                byte_off = (ry / 4u) * st.pitch + (rx / 4u) * bsz;
            } else {
                uint32_t bpp = w ? (st.pitch / w) : 4u;
                byte_off = ry * st.pitch + rx * bpp;
            }
            if (byte_off >= st.size) byte_off = 0;
        }
        mem_w32(locked_rect_va + 0, st.pitch);
        mem_w32(locked_rect_va + 4, st.guest_va + byte_off);
        return S_OK_VAL;
    }
};

MetalD3D9& g_d3d() {
    static MetalD3D9* inst = new MetalD3D9();
    return *inst;
}

// ============================================================================
// Helper: Fill D3DCAPS9 (304 bytes) & D3DADAPTER_IDENTIFIER9 (1096 bytes)
// ============================================================================

void write_d3dcaps9(uint32_t dst_va) {
    if (!dst_va) return;
    std::memset(g_mem + dst_va, 0, 304);
    auto w32 = [&](uint32_t off, uint32_t v) { mem_w32(dst_va + off, v); };
    auto wf  = [&](uint32_t off, float v) { uint32_t u; std::memcpy(&u, &v, 4); mem_w32(dst_va + off, u); };

    w32(0,   1);          // DeviceType = D3DDEVTYPE_HAL
    w32(4,   0);          // AdapterOrdinal
    w32(8,   0x00020000u);// Caps (READ_SCANLINE)
    w32(12,  0x60020000u);// Caps2 (DYNAMICTEXTURES | CANAUTOGENMIPMAP | FULLSCREENGAMMA)
    w32(16,  0x00000320u);// Caps3 (ALPHA_FULLSCREEN_FLIP_OR_DISCARD | COPY_TO_VIDMEM | COPY_TO_SYSTEMMEM)
    w32(20,  0x80000001u);// PresentationIntervals (IMMEDIATE | ONE)
    w32(24,  1);          // CursorCaps
    w32(28,  0x001BBEF0u);// DevCaps (HWTRANSFORMANDLIGHT | PUREDEVICE | HWRASTERIZATION | TEXTUREVIDEOMEMORY | DRAWPRIMITIVES2EX)
    w32(32,  0x000BFEF2u);// PrimitiveMiscCaps (MASKZ | CULLNONE/CW/CCW | COLORWRITEENABLE | TSSARGTEMP | BLENDOP | INDEPENDENTWRITEMASKS | SEPARATEALPHABLEND | MRTINDEPENDENTBITDEPTHS | MRTPOSTPIXELSHADERBLENDING)
    w32(36,  0x07732191u);// RasterCaps (ZTEST | ANISOTROPY | DEPTHBIAS | SLOPESCALEDEPTHBIAS | SCISSORTEST | MIPMAPLODBIAS)
    w32(40,  0x000000FFu);// ZCmpCaps (ALL)
    w32(44,  0x00003FFFu);// SrcBlendCaps (ALL)
    w32(48,  0x00003FFFu);// DestBlendCaps (ALL)
    w32(52,  0x000000FFu);// AlphaCmpCaps (ALL)
    w32(56,  0x00084208u);// ShadeCaps
    w32(60,  0x0001EC7Fu);// TextureCaps (PERSPECTIVE | ALPHA | CUBEMAP | VOLUMEMAP | MIPMAP | MIPCUBEMAP | MIPVOLUMEMAP | NONPOW2CONDITIONAL)
    w32(64,  0x07030700u);// TextureFilterCaps (+ MAGFANISOTROPIC)
    w32(68,  0x07030700u);// CubeTextureFilterCaps
    w32(72,  0x07030700u);// VolumeTextureFilterCaps
    w32(76,  0x0000003Fu);// TextureAddressCaps
    w32(80,  0x0000003Fu);// VolumeTextureAddressCaps
    w32(84,  0x0000001Fu);// LineCaps
    w32(88,  8192);       // MaxTextureWidth
    w32(92,  8192);       // MaxTextureHeight
    w32(96,  2048);       // MaxVolumeExtent
    w32(100, 8192);       // MaxTextureRepeat
    w32(104, 8192);       // MaxTextureAspectRatio
    w32(108, 16);         // MaxAnisotropy
    wf (112, 1e10f);      // MaxVertexW
    wf (116, -8192.0f);   // GuardBandLeft
    wf (120, -8192.0f);   // GuardBandTop
    wf (124,  8192.0f);   // GuardBandRight
    wf (128,  8192.0f);   // GuardBandBottom
    wf (132,  0.0f);      // ExtentsAdjust
    w32(136, 0x000001FFu);// StencilCaps (ALL + TWOSIDED)
    w32(140, 0x00080008u);// FVFCaps
    w32(144, 0x03FFFFFFu);// TextureOpCaps
    w32(148, 8);          // MaxTextureBlendStages
    w32(152, 16);         // MaxSimultaneousTextures
    w32(156, 0x0000017Bu);// VertexProcessingCaps
    w32(160, 8);          // MaxActiveLights
    w32(164, 6);          // MaxUserClipPlanes
    w32(168, 4);          // MaxVertexBlendMatrices
    w32(172, 256);        // MaxVertexBlendMatrixIndex
    wf (176, 64.0f);      // MaxPointSize
    w32(180, 0x00FFFFFFu);// MaxPrimitiveCount
    w32(184, 0x00FFFFFFu);// MaxVertexIndex
    w32(188, 16);         // MaxStreams
    w32(192, 256);        // MaxStreamStride
    w32(196, 0xFFFE0300u);// VertexShaderVersion = vs_3_0
    w32(200, 256);        // MaxVertexShaderConst
    w32(204, 0xFFFF0300u);// PixelShaderVersion = ps_3_0
    wf (208, 65504.0f);   // PixelShader1xMaxValue
    w32(212, 0x00000051u);// DevCaps2 (STREAMOFFSET | VERTEXELEMENTSCANSHARESTREAMOFFSET)
    wf (216, 1.0f);       // MaxNpatchTessellationLevel
    w32(224, 0);          // MasterAdapterOrdinal
    w32(228, 0);          // AdapterOrdinalInGroup
    w32(232, 1);          // NumberOfAdaptersInGroup
    w32(236, 0x000003FFu);// DeclTypes (UBYTE4N | SHORT2N | SHORT4N | USHORT2N | USHORT4N | UDEC3 | DEC3N | FLOAT16_2 | FLOAT16_4)
    w32(240, 4);          // NumSimultaneousRTs = 4 (MRT!)
    w32(244, 0x03000300u);// StretchRectFilterCaps
    // VS20Caps (offset 248..260)
    w32(248, 1); w32(252, 24); w32(256, 32); w32(260, 512);
    // PS20Caps (offset 264..276)
    w32(264, 31); w32(268, 24); w32(272, 32); w32(276, 512);
    w32(280, 0x03030700u);// VertexTextureFilterCaps
    w32(284, 65535);      // MaxVShaderInstructionsExecuted
    w32(288, 65535);      // MaxPShaderInstructionsExecuted
    w32(292, 4096);       // MaxVertexShader30InstructionSlots
    w32(296, 4096);       // MaxPixelShader30InstructionSlots
}

// ============================================================================
// ============================================================================
// Self-Contained Shader Blob Serialization (BPH2) for Burnout ShaderCache
// ============================================================================

uint64_t fnv1a_bytes(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) { h ^= data[i]; h *= 1099511628211ULL; }
    return h;
}

void kick_async_metal_compile(id<MTLDevice> mtl_dev, std::shared_ptr<CompiledShaderObj> cs, const std::string& label) {
    if (mtl_dev) {
        @autoreleasepool {
            NSString* msl_ns = [NSString stringWithUTF8String:cs->tr.msl_source.c_str()];
            if (!msl_ns) {
                std::lock_guard<std::mutex> clk(cs->compile_mtx);
                cs->compile_done = true;
                cs->compile_cv.notify_all();
                return;
            }
            std::string fn_name = cs->tr.entry_msl_name;
            MTLCompileOptions* opts = make_mtl_compile_options(cs->is_pixel);
            [mtl_dev newLibraryWithSource:msl_ns options:opts completionHandler:^(id<MTLLibrary> lib, NSError* err) {
                id<MTLFunction> fn = nil;
                if (lib) {
                    fn = [lib newFunctionWithName:[NSString stringWithUTF8String:fn_name.c_str()]];
                } else if (err) {
                    std::fprintf(stderr, "[D3DX/Metal] Async Compile FAILED (%s): %s\n",
                                 label.c_str(), [[err localizedDescription] UTF8String]);
                }
                {
                    std::lock_guard<std::mutex> clk(cs->compile_mtx);
                    cs->mtl_lib = lib;
                    cs->mtl_fn = fn;
                    cs->compile_done = true;
                }
                cs->compile_cv.notify_all();
            }];
        }
    } else {
        std::lock_guard<std::mutex> clk(cs->compile_mtx);
        cs->compile_done = true;
    }
}

std::vector<uint8_t> serialize_shader_blob(const CompiledShaderObj& cs, uint32_t session_nonce) {
    std::vector<uint8_t> out;
    auto put_u32 = [&](uint32_t v) {
        size_t o = out.size(); out.resize(o + 4); std::memcpy(out.data() + o, &v, 4);
    };
    auto put_u64 = [&](uint64_t v) {
        size_t o = out.size(); out.resize(o + 8); std::memcpy(out.data() + o, &v, 8);
    };
    auto put_u8 = [&](uint8_t v) { out.push_back(v); };
    auto put_str = [&](const std::string& s) {
        put_u32(static_cast<uint32_t>(s.size()));
        if (!s.empty()) {
            size_t o = out.size(); out.resize(o + s.size()); std::memcpy(out.data() + o, s.data(), s.size());
        }
    };

    // Header (24 bytes): magic(0), nonce(4), obj_id(8), total_size(12), payload_hash(16..23)
    put_u32(BP_SHADER_MAGIC);
    put_u32(session_nonce);
    put_u32(cs.obj_id);
    put_u32(0u); // patched below
    put_u64(0ULL); // patched below

    size_t payload_off = out.size();
    put_u8(cs.is_pixel ? 1 : 0);
    put_u8(cs.tr.outputs_depth ? 1 : 0);
    put_u32(cs.tr.input_attr_mask);
    put_u32(cs.tr.sampler_mask);
    put_u32(cs.tr.color_output_mask);
    for (int i = 0; i < 16; ++i) put_u8(static_cast<uint8_t>(cs.tr.sampler_kinds[i]));
    put_str(cs.debug_label);
    put_str(cs.tr.entry_msl_name);
    put_str(cs.tr.msl_source);
    put_u32(static_cast<uint32_t>(cs.tr.constants.size()));
    for (const auto& rc : cs.tr.constants) {
        put_str(rc.name);
        put_u32(static_cast<uint32_t>(rc.reg_set));
        put_u32(rc.reg_index);
        put_u32(rc.reg_count);
        put_u32(rc.rows);
        put_u32(rc.cols);
        put_u32(rc.elements);
        put_u32(rc.param_class);
        put_u32(rc.param_type);
        put_u8(static_cast<uint8_t>(rc.sampler_kind));
    }

    // Pad to 4-byte multiple (D3D9 shader bytecode size is always multiple of 4)
    while (out.size() & 3u) out.push_back(0);
    uint32_t total_sz = static_cast<uint32_t>(out.size());
    uint64_t h = fnv1a_bytes(out.data() + payload_off, out.size() - payload_off);
    std::memcpy(out.data() + 12, &total_sz, 4);
    std::memcpy(out.data() + 16, &h, 8);
    return out;
}

uint32_t resolve_shader_from_pfunc(uint32_t pfunc) {
    if (!pfunc) return 0;
    uint32_t magic = mem_r32(pfunc);
    if (magic != BP_SHADER_MAGIC) return 0; // require BPH5 (older BPH3/BPH4 caches auto-invalidated by VFS::init)
    uint32_t nonce = mem_r32(pfunc + 4);
    uint32_t saved_id = mem_r32(pfunc + 8);
    uint32_t total_sz = mem_r32(pfunc + 12);
    uint64_t payload_hash = mem_r64(pfunc + 16);

    id<MTLDevice> mtl_dev = nil;
    std::shared_ptr<CompiledShaderObj> cs;
    {
        auto& g = g_d3d();
        g.init_metal_device();
        std::lock_guard<std::mutex> lk(g.mtx);
        if (nonce == g.session_nonce && g.compiled_shaders.count(saved_id)) {
            return saved_id;
        }
        auto it = g.shader_blob_cache.find(payload_hash);
        if (it != g.shader_blob_cache.end() && g.compiled_shaders.count(it->second)) {
            return it->second;
        }
        if (total_sz < 40u || total_sz > 2u * 1024u * 1024u) return 0;

        // Deserialize BPH2 blob loaded from Burnout Paradise's disk ShaderCache
        const uint8_t* base = g_mem + pfunc;
        size_t pos = 24;
        auto get_u8 = [&](uint8_t& v) -> bool {
            if (pos + 1 > total_sz) return false;
            v = base[pos++]; return true;
        };
        auto get_u32 = [&](uint32_t& v) -> bool {
            if (pos + 4 > total_sz) return false;
            std::memcpy(&v, base + pos, 4); pos += 4; return true;
        };
        auto get_str = [&](std::string& s) -> bool {
            uint32_t n = 0; if (!get_u32(n) || pos + n > total_sz) return false;
            s.assign(reinterpret_cast<const char*>(base + pos), n); pos += n; return true;
        };

        cs = std::make_shared<CompiledShaderObj>();
        cs->tr.ok = true;
        uint8_t b_px = 0, b_dep = 0;
        if (!get_u8(b_px) || !get_u8(b_dep)) return 0;
        cs->is_pixel = (b_px != 0);
        cs->tr.is_pixel = cs->is_pixel;
        cs->tr.outputs_depth = (b_dep != 0);
        if (!get_u32(cs->tr.input_attr_mask) || !get_u32(cs->tr.sampler_mask) ||
            !get_u32(cs->tr.color_output_mask)) return 0;
        for (int i = 0; i < 16; ++i) {
            uint8_t k = 0; if (!get_u8(k)) return 0;
            cs->tr.sampler_kinds[i] = static_cast<bp::d3d9::SamplerKind>(k);
        }
        if (!get_str(cs->debug_label)) return 0;
        if (!get_str(cs->tr.entry_msl_name) || !get_str(cs->tr.msl_source)) return 0;
        if (magic == 0x33485042u && !cs->is_pixel) {
            // Upgrade legacy BPH3 cached vertex shaders in-place for Metal Z-prepass invariance
            const std::string old_pos = "float4 _pos [[position]];";
            size_t p = cs->tr.msl_source.find(old_pos);
            if (p != std::string::npos) {
                cs->tr.msl_source.replace(p, old_pos.size(), "float4 _pos [[position]] [[invariant]];");
            }
        }
        uint32_t nconst = 0;
        if (!get_u32(nconst) || nconst > 1024u) return 0;
        cs->tr.constants.resize(nconst);
        for (uint32_t i = 0; i < nconst; ++i) {
            auto& rc = cs->tr.constants[i];
            uint32_t rset = 0; uint8_t sk = 0;
            if (!get_str(rc.name) || !get_u32(rset) || !get_u32(rc.reg_index) ||
                !get_u32(rc.reg_count) || !get_u32(rc.rows) || !get_u32(rc.cols) ||
                !get_u32(rc.elements) || !get_u32(rc.param_class) || !get_u32(rc.param_type) ||
                !get_u8(sk)) return 0;
            rc.reg_set = static_cast<bp::d3d9::ConstantRegisterSet>(rset);
            rc.sampler_kind = static_cast<bp::d3d9::SamplerKind>(sk);
        }

        cs->obj_id = g.next_id++;
        cs->max_const_reg = compute_max_const_reg(cs->tr);
        uint32_t owned_va = GuestMemory::instance().heap_alloc(total_sz, false);
        if (owned_va) {
            std::memcpy(g_mem + owned_va, g_mem + pfunc, total_sz);
            cs->guest_blob_va = owned_va;
        } else {
            cs->guest_blob_va = pfunc;
        }
        cs->guest_blob_size = total_sz;
        for (const auto& rc : cs->tr.constants) {
            uint32_t nva = GuestMemory::instance().alloc_com_mem(static_cast<uint32_t>(rc.name.size() + 1u), 4u);
            std::memcpy(g_mem + nva, rc.name.c_str(), rc.name.size() + 1u);
            cs->const_name_vas.push_back(nva);
        }
        cs->const_table_va = alloc_com_obj(g.vt_ctable, cs->obj_id);
        g.compiled_shaders[cs->obj_id] = cs;
        g.shader_blob_cache[payload_hash] = cs->obj_id;
        mtl_dev = g.dev;
    }

    std::shared_ptr<PrewarmedShader> pw;
    {
        auto& reg = g_prewarm_shaders();
        std::lock_guard<std::mutex> plk(reg.mtx);
        auto pit = reg.map.find(payload_hash);
        if (pit != reg.map.end()) {
            pw = pit->second;
            reg.map.erase(pit);
        }
    }
    if (pw) {
        bool already_done = false;
        id<MTLLibrary> lib = nil;
        id<MTLFunction> fn = nil;
        {
            std::lock_guard<std::mutex> plk(pw->mtx);
            already_done = pw->done;
            if (already_done) {
                lib = pw->lib;
                fn = pw->fn;
            }
        }
        std::lock_guard<std::mutex> clk(cs->compile_mtx);
        if (already_done) {
            cs->mtl_lib = lib;
            cs->mtl_fn = fn;
            cs->compile_done = true;
        } else {
            cs->prewarm_ref = pw;
        }
    } else {
        kick_async_metal_compile(mtl_dev, cs, "ShaderCache");
    }
    return cs->obj_id;
}

// Helper: Build Guest COM Vtables
// ============================================================================

uint32_t make_stub(const std::string& name, uint32_t nargs, uint32_t ret = S_OK_VAL) {
    return Dispatch::instance().register_com_thunk(name, [nargs, ret](X86Context* c) {
        ret_stdcall(c, nargs, ret);
    });
}

void build_all_vtables() {
    auto& m = g_d3d();
    auto& d = Dispatch::instance();
    if (m.vt_d3d9 != 0) return;

    auto th = [&](const char* name, auto&& fn) {
        return d.register_com_thunk(name, std::forward<decltype(fn)>(fn));
    };

    // ---- ID3DXBuffer (5 slots) ----
    {
        std::vector<uint32_t> vt(5);
        vt[0] = make_stub("ID3DXBuffer::QI", 3, S_OK_VAL);
        vt[1] = th("ID3DXBuffer::AddRef", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 1;
            if (g.d3dx_bufs.count(id)) r = ++g.d3dx_bufs[id]->ref_count;
            ret_stdcall(c, 1, r);
        });
        vt[2] = th("ID3DXBuffer::Release", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 0;
            auto it = g.d3dx_bufs.find(id);
            if (it != g.d3dx_bufs.end()) {
                if (it->second->ref_count > 1) r = --it->second->ref_count;
                else g.d3dx_bufs.erase(it);
            }
            ret_stdcall(c, 1, r);
        });
        vt[3] = th("ID3DXBuffer::GetBufferPointer", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t ptr = g.d3dx_bufs.count(id) ? g.d3dx_bufs[id]->data_va : 0;
            ret_stdcall(c, 1, ptr);
        });
        vt[4] = th("ID3DXBuffer::GetBufferSize", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t sz = g.d3dx_bufs.count(id) ? g.d3dx_bufs[id]->size : 0;
            ret_stdcall(c, 1, sz);
        });
        m.vt_d3dxbuf = d.create_com_vtable(vt);
    }

    // ---- ID3DXConstantTable (30 slots, inherits ID3DXBuffer) ----
    {
        std::vector<uint32_t> vt(30);
        vt[0] = make_stub("ID3DXConstantTable::QI", 3, S_OK_VAL);
        vt[1] = make_stub("ID3DXConstantTable::AddRef", 1, 2);
        vt[2] = make_stub("ID3DXConstantTable::Release", 1, 1);
        vt[3] = th("ID3DXConstantTable::GetBufferPointer", [](X86Context* c) {
            uint32_t sid = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t ptr = g.compiled_shaders.count(sid) ? g.compiled_shaders[sid]->guest_blob_va : 0;
            ret_stdcall(c, 1, ptr);
        });
        vt[4] = th("ID3DXConstantTable::GetBufferSize", [](X86Context* c) {
            uint32_t sid = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t sz = g.compiled_shaders.count(sid) ? g.compiled_shaders[sid]->guest_blob_size : 0;
            ret_stdcall(c, 1, sz);
        });
        vt[5] = th("ID3DXConstantTable::GetDesc", [](X86Context* c) {
            // (this, D3DXCONSTANTTABLE_DESC* pDesc): Creator(0), Version(4), Constants(8)
            uint32_t sid = get_com_id(stack_arg(c, 0));
            uint32_t pdesc = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pdesc && g.compiled_shaders.count(sid)) {
                auto& cs = g.compiled_shaders[sid];
                mem_w32(pdesc + 0, 0);
                mem_w32(pdesc + 4, cs->is_pixel ? 0xFFFF0300u : 0xFFFE0300u);
                mem_w32(pdesc + 8, static_cast<uint32_t>(cs->tr.constants.size()));
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[6] = th("ID3DXConstantTable::GetConstantDesc", [](X86Context* c) {
            // (this, D3DXHANDLE hConstant, D3DXCONSTANT_DESC* pDesc, UINT* pCount)
            uint32_t sid = get_com_id(stack_arg(c, 0));
            uint32_t h = stack_arg(c, 1); // 1-based index into constants!
            uint32_t pdesc = stack_arg(c, 2);
            uint32_t pcnt = stack_arg(c, 3);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (!g.compiled_shaders.count(sid) || h == 0) {
                if (pcnt) mem_w32(pcnt, 0);
                ret_stdcall(c, 4, D3DERR_INVALIDCALL);
                return;
            }
            auto& cs = g.compiled_shaders[sid];
            uint32_t idx = h - 1u;
            if (idx >= cs->tr.constants.size()) {
                if (pcnt) mem_w32(pcnt, 0);
                ret_stdcall(c, 4, D3DERR_INVALIDCALL);
                return;
            }
            const auto& rc = cs->tr.constants[idx];
            if (pdesc) {
                // D3DXCONSTANT_DESC (48 bytes on 32-bit x86):
                // +0: Name, +4: RegisterSet, +8: RegisterIndex, +12: RegisterCount,
                // +16: Class, +20: Type, +24: Rows, +28: Columns, +32: Elements,
                // +36: StructMembers, +40: Bytes, +44: DefaultValue
                std::memset(g_mem + pdesc, 0, 48);
                mem_w32(pdesc + 0,  cs->const_name_vas[idx]);
                mem_w32(pdesc + 4,  static_cast<uint32_t>(rc.reg_set));
                mem_w32(pdesc + 8,  rc.reg_index);
                mem_w32(pdesc + 12, rc.reg_count);
                mem_w32(pdesc + 16, rc.param_class);
                mem_w32(pdesc + 20, rc.param_type);
                mem_w32(pdesc + 24, rc.rows);
                mem_w32(pdesc + 28, rc.cols);
                mem_w32(pdesc + 32, rc.elements);
                mem_w32(pdesc + 36, 0);
                mem_w32(pdesc + 40, rc.rows * rc.cols * rc.elements * 4u);
                mem_w32(pdesc + 44, 0);
            }
            if (pcnt) mem_w32(pcnt, 1);
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[7] = th("ID3DXConstantTable::GetSamplerIndex", [](X86Context* c) {
            uint32_t sid = get_com_id(stack_arg(c, 0));
            uint32_t h = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t res = 0xFFFFFFFFu;
            if (g.compiled_shaders.count(sid) && h > 0 && h - 1 < g.compiled_shaders[sid]->tr.constants.size()) {
                const auto& rc = g.compiled_shaders[sid]->tr.constants[h - 1];
                if (rc.reg_set == bp::d3d9::ConstantRegisterSet::Sampler) res = rc.reg_index;
            }
            ret_stdcall(c, 2, res);
        });
        vt[8] = th("ID3DXConstantTable::GetConstant", [](X86Context* c) {
            // (this, D3DXHANDLE hParent, UINT Index)
            uint32_t sid = get_com_id(stack_arg(c, 0));
            uint32_t idx = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t h = 0;
            if (g.compiled_shaders.count(sid) && idx < g.compiled_shaders[sid]->tr.constants.size()) {
                h = idx + 1u;
            }
            ret_stdcall(c, 3, h);
        });
        vt[9] = th("ID3DXConstantTable::GetConstantByName", [](X86Context* c) {
            uint32_t sid = get_com_id(stack_arg(c, 0));
            std::string name = read_guest_cstr(stack_arg(c, 2));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t h = 0;
            if (g.compiled_shaders.count(sid)) {
                const auto& vec = g.compiled_shaders[sid]->tr.constants;
                for (size_t i = 0; i < vec.size(); ++i) {
                    if (vec[i].name == name) { h = static_cast<uint32_t>(i + 1); break; }
                }
            }
            ret_stdcall(c, 3, h);
        });
        vt[10] = make_stub("ID3DXConstantTable::GetConstantElement", 3, 0);
        static constexpr uint32_t kCTableSetArgCounts[19] = {
            2, // 11: SetDefaults(this, pDev)
            5, // 12: SetValue(this, pDev, hConst, pData, Bytes)
            4, // 13: SetBool
            5, // 14: SetBoolArray
            4, // 15: SetInt
            5, // 16: SetIntArray
            4, // 17: SetFloat
            5, // 18: SetFloatArray
            4, // 19: SetVector
            5, // 20: SetVectorArray
            4, // 21: SetMatrix
            5, // 22: SetMatrixArray
            5, // 23: SetMatrixPointerArray
            4, // 24: SetMatrixTranspose
            5, // 25: SetMatrixTransposeArray
            5, // 26: SetMatrixTransposePointerArray
            4, 5, 5
        };
        for (int i = 11; i < 30; ++i) {
            vt[i] = make_stub("ID3DXConstantTable::Set_" + std::to_string(i), kCTableSetArgCounts[i - 11], S_OK_VAL);
        }
        m.vt_ctable = d.create_com_vtable(vt);
    }

    // ---- IDirect3DVertexDeclaration9 (5 slots) ----
    {
        std::vector<uint32_t> vt(5);
        vt[0] = make_stub("IDirect3DVertexDeclaration9::QI", 3, S_OK_VAL);
        vt[1] = th("IDirect3DVertexDeclaration9::AddRef", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 1;
            if (auto it = g.vdecls.find(id); it != g.vdecls.end()) r = ++it->second->ref_count;
            ret_stdcall(c, 1, r);
        });
        vt[2] = th("IDirect3DVertexDeclaration9::Release", [](X86Context* c) {
            uint32_t self_va = stack_arg(c, 0);
            uint32_t id = get_com_id(self_va);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 0;
            if (auto it = g.vdecls.find(id); it != g.vdecls.end()) {
                if (it->second->ref_count > 1) r = --it->second->ref_count;
                else {
                    if (g.cur_vdecl_va == self_va) { g.cur_vdecl_va = 0; g.cur_vdecl_obj.reset(); g.pso_dirty = true; }
                    g.vdecls.erase(it);
                }
            }
            ret_stdcall(c, 1, r);
        });
        vt[3] = th("IDirect3DVertexDeclaration9::GetDevice", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1); if (pp) mem_w32(pp, g_d3d().device_va);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[4] = make_stub("IDirect3DVertexDeclaration9::GetDeclaration", 3, S_OK_VAL);
        m.vt_vdecl = d.create_com_vtable(vt);
    }

    // ---- IDirect3DVertexShader9 & IDirect3DPixelShader9 (5 slots) ----
    {
        std::vector<uint32_t> vt(5);
        vt[0] = make_stub("IDirect3DShader9::QI", 3, S_OK_VAL);
        vt[1] = th("IDirect3DShader9::AddRef", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 1;
            if (auto it = g.shader_handles.find(id); it != g.shader_handles.end()) r = ++it->second->ref_count;
            ret_stdcall(c, 1, r);
        });
        vt[2] = th("IDirect3DShader9::Release", [](X86Context* c) {
            uint32_t self_va = stack_arg(c, 0);
            uint32_t id = get_com_id(self_va);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 0;
            if (auto it = g.shader_handles.find(id); it != g.shader_handles.end()) {
                if (it->second->ref_count > 1) r = --it->second->ref_count;
                else {
                    if (g.cur_vs_va == self_va) { g.cur_vs_va = 0; g.cur_vs_obj.reset(); g.pso_dirty = true; }
                    if (g.cur_ps_va == self_va) { g.cur_ps_va = 0; g.cur_ps_obj.reset(); g.pso_dirty = true; }
                    g.shader_handles.erase(it);
                }
            }
            ret_stdcall(c, 1, r);
        });
        vt[3] = th("IDirect3DShader9::GetDevice", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1); if (pp) mem_w32(pp, g_d3d().device_va);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[4] = th("IDirect3DShader9::GetFunction", [](X86Context* c) {
            // (this, void* pData, UINT* pSizeOfData)
            uint32_t sh_id = get_com_id(stack_arg(c, 0));
            uint32_t pdata = stack_arg(c, 1);
            uint32_t psize = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto sit = g.shader_handles.find(sh_id);
            if (sit == g.shader_handles.end() || !g.compiled_shaders.count(sit->second->compiled_id)) {
                if (psize) mem_w32(psize, 0);
                ret_stdcall(c, 3, D3DERR_INVALIDCALL);
                return;
            }
            auto& cs = g.compiled_shaders[sit->second->compiled_id];
            if (!pdata) {
                if (psize) mem_w32(psize, cs->guest_blob_size);
                ret_stdcall(c, 3, S_OK_VAL);
                return;
            }
            uint32_t cap = psize ? mem_r32(psize) : cs->guest_blob_size;
            uint32_t n = std::min(cap, cs->guest_blob_size);
            if (n > 0 && cs->guest_blob_va) {
                std::memcpy(g_mem + pdata, g_mem + cs->guest_blob_va, n);
            }
            if (psize) mem_w32(psize, n);
            ret_stdcall(c, 3, S_OK_VAL);
        });
        m.vt_vs = d.create_com_vtable(vt);
        m.vt_ps = m.vt_vs;
    }

    // ---- IDirect3DQuery9 (8 slots) ----
    {
        std::vector<uint32_t> vt(8);
        vt[0] = make_stub("IDirect3DQuery9::QI", 3, S_OK_VAL);
        vt[1] = th("IDirect3DQuery9::AddRef", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 1;
            if (auto it = g.queries.find(id); it != g.queries.end()) r = ++it->second->ref_count;
            ret_stdcall(c, 1, r);
        });
        vt[2] = th("IDirect3DQuery9::Release", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 0;
            if (auto it = g.queries.find(id); it != g.queries.end()) {
                if (it->second->ref_count > 1) r = --it->second->ref_count;
                else g.queries.erase(it);
            }
            ret_stdcall(c, 1, r);
        });
        vt[3] = th("IDirect3DQuery9::GetDevice", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1); if (pp) mem_w32(pp, g_d3d().device_va);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[4] = th("IDirect3DQuery9::GetType", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            ret_stdcall(c, 1, g.queries.count(id) ? g.queries[id]->type : 8u);
        });
        vt[5] = make_stub("IDirect3DQuery9::GetDataSize", 1, 4);
        vt[6] = make_stub("IDirect3DQuery9::Issue", 2, S_OK_VAL);
        vt[7] = th("IDirect3DQuery9::GetData", [](X86Context* c) {
            // (this, void* pData, DWORD dwSize, DWORD dwGetDataFlags)
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t pdata = stack_arg(c, 1);
            uint32_t sz = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t qtype = g.queries.count(id) ? g.queries[id]->type : 8u;
            if (pdata && sz >= 4) {
                // D3DQUERYTYPE_EVENT=8 -> TRUE(1), OCCLUSION=9 -> 1000 visible pixels
                mem_w32(pdata, (qtype == 9) ? 1000u : 1u);
            } else if (pdata && sz >= 1) {
                mem_w8(pdata, 1);
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        m.vt_query = d.create_com_vtable(vt);
    }

    // Helper for common IDirect3DResource9 slots (0..10) with real refcounting & GPU-deferred release
    auto fill_resource_slots = [&](std::vector<uint32_t>& vt, uint32_t rtype) {
        vt[0] = make_stub("Res::QI", 3, S_OK_VAL);
        vt[1] = th("Res::AddRef", [rtype](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 1;
            if (rtype == 6u || rtype == 7u) {
                auto it = g.buffers.find(id);
                if (it != g.buffers.end()) r = ++it->second->ref_count;
            } else if (rtype == 3u || rtype == 4u || rtype == 5u) {
                auto it = g.textures.find(id);
                if (it != g.textures.end()) r = ++it->second->ref_count;
            } else if (rtype == 1u) {
                auto it = g.surfaces.find(id);
                if (it != g.surfaces.end()) {
                    r = ++it->second->ref_count;
                    auto tit = g.textures.find(it->second->tex_id);
                    if (tit != g.textures.end() && tit->second->kind != 3) tit->second->ref_count++;
                }
            }
            ret_stdcall(c, 1, r);
        });
        vt[2] = th("Res::Release", [rtype](X86Context* c) {
            uint32_t self_va = stack_arg(c, 0);
            uint32_t id = get_com_id(self_va);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto destroy_texture_if_zero = [&](std::unordered_map<uint32_t, std::shared_ptr<TextureObj>>::iterator tit, uint32_t tex_va_hint) {
                auto t = tit->second;
                t->ref_count = 0;
                for (int ti = 0; ti < 16; ++ti) {
                    if ((tex_va_hint && g.cur_tex_va[ti] == tex_va_hint) ||
                        (g.cur_tex_obj[ti] && g.cur_tex_obj[ti]->obj_id == t->obj_id)) {
                        g.cur_tex_va[ti] = 0;
                        g.cur_tex_obj[ti].reset();
                    }
                }
                for (auto& skv : t->surf_vas) {
                    uint32_t sid = get_com_id(skv.second);
                    bool was_bound = false;
                    for (auto& rtv : g.cur_rt_va) {
                        if (rtv == skv.second) { rtv = 0; was_bound = true; }
                    }
                    if (g.cur_ds_va == skv.second) {
                        g.cur_ds_va = 0;
                        g.cur_ds_is_d16 = false;
                        was_bound = true;
                    }
                    if (was_bound) { g.end_render_pass(); g.pso_dirty = true; }
                    g.surfaces.erase(sid);
                }
                g.retired_tex_objs.push_back(t);
                g.textures.erase(tit);
            };
            uint32_t r = 0;
            if (rtype == 6u || rtype == 7u) {
                auto it = g.buffers.find(id);
                if (it != g.buffers.end()) {
                    if (it->second->ref_count > 1) {
                        r = --it->second->ref_count;
                    } else {
                        it->second->ref_count = 0;
                        // Clear any bound stream/IB slots referencing this buffer
                        if (g.cur_ib_va == self_va) { g.cur_ib_va = 0; g.cur_ib_obj.reset(); }
                        for (int si = 0; si < 8; ++si) {
                            if (g.streams[si].vb_va == self_va) {
                                g.streams[si].vb_va = 0;
                                if (si < 4) g.cur_vb_obj[si].reset();
                            }
                        }
                        g.retired_buf_objs.push_back(it->second);
                        g.buffers.erase(it);
                    }
                }
            } else if (rtype == 3u || rtype == 4u || rtype == 5u) {
                auto it = g.textures.find(id);
                if (it != g.textures.end() && id != g.bb_tex_id && id != g.ds_tex_id) {
                    if (it->second->ref_count > 1) {
                        r = --it->second->ref_count;
                    } else {
                        destroy_texture_if_zero(it, self_va);
                    }
                }
            } else if (rtype == 1u) {
                auto it = g.surfaces.find(id);
                if (it != g.surfaces.end() && id != g.bb_surf_id && id != g.ds_surf_id) {
                    uint32_t parent_tex = it->second->tex_id;
                    auto tit = g.textures.find(parent_tex);
                    if (tit != g.textures.end() && tit->second->kind != 3) {
                        if (it->second->ref_count > 0) r = --it->second->ref_count;
                        if (parent_tex != g.bb_tex_id && parent_tex != g.ds_tex_id) {
                            if (tit->second->ref_count > 1) {
                                --tit->second->ref_count;
                            } else {
                                destroy_texture_if_zero(tit, 0);
                            }
                        }
                    } else if (it->second->ref_count > 1) {
                        r = --it->second->ref_count;
                    } else {
                        it->second->ref_count = 0;
                        if (tit != g.textures.end() && tit->second->kind == 3 &&
                            parent_tex != g.bb_tex_id && parent_tex != g.ds_tex_id) {
                            bool was_bound = false;
                            for (auto& rtv : g.cur_rt_va) {
                                if (rtv == self_va) { rtv = 0; was_bound = true; }
                            }
                            if (g.cur_ds_va == self_va) {
                                g.cur_ds_va = 0;
                                g.cur_ds_is_d16 = false;
                                was_bound = true;
                            }
                            if (was_bound) { g.end_render_pass(); g.pso_dirty = true; }
                            g.retired_tex_objs.push_back(tit->second);
                            g.textures.erase(tit);
                            g.surfaces.erase(it);
                        }
                    }
                }
            }
            ret_stdcall(c, 1, r);
        });
        vt[3] = th("Res::GetDevice", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1); if (pp) mem_w32(pp, g_d3d().device_va);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[4] = make_stub("Res::SetPrivateData", 5, S_OK_VAL);
        vt[5] = make_stub("Res::GetPrivateData", 4, D3DERR_NOTFOUND);
        vt[6] = make_stub("Res::FreePrivateData", 2, S_OK_VAL);
        vt[7] = make_stub("Res::SetPriority", 2, 0);
        vt[8] = make_stub("Res::GetPriority", 1, 0);
        vt[9] = make_stub("Res::PreLoad", 1, S_OK_VAL);
        vt[10] = make_stub("Res::GetType", 1, rtype);
    };

    // ---- IDirect3DVertexBuffer9 & IDirect3DIndexBuffer9 (14 slots) ----
    auto make_buf_vtable = [&](bool is_ib) {
        std::vector<uint32_t> vt(14);
        fill_resource_slots(vt, is_ib ? 7u : 6u);
        vt[11] = th(is_ib ? "IB::Lock" : "VB::Lock", [](X86Context* c) {
            // (this, OffsetToLock, SizeToLock, void** ppbData, Flags)
            uint32_t bid = get_com_id(stack_arg(c, 0));
            uint32_t off = stack_arg(c, 1);
            uint32_t sz = stack_arg(c, 2);
            uint32_t ppdata = stack_arg(c, 3);
            uint32_t flags = stack_arg(c, 4);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.buffers.find(bid);
            if (it == g.buffers.end()) { ret_stdcall(c, 5, D3DERR_INVALIDCALL); return; }
            auto& b = it->second;
            b->lock_offset = off;
            b->lock_size = (sz == 0) ? (b->length - std::min(off, b->length)) : sz;
            b->lock_flags = flags;
            // D3D9 dynamic buffer renaming: NEVER overwrite an MTLBuffer that has been bound to
            // an in-flight/uncommitted Metal draw call! On D3DLOCK_DISCARD (0x2000), or any
            // non-NOOVERWRITE lock of a DYNAMIC buffer after it was bound, swap in a fresh buffer
            // and retire the old one until the current command buffer completes on the GPU.
            const bool is_discard  = (flags & 0x2000u) != 0;
            const bool is_noover   = ((b->usage & 0x200u) != 0) && ((flags & 0x1000u) != 0);
            const bool is_readonly = (flags & 0x0010u) != 0;
            if (g.dev && b->mtl_buf && !is_readonly && (is_discard || (!is_noover && b->dynamic_bound))) {
                g.retired_bufs.push_back({b, b->mtl_buf});
                id<MTLBuffer> fresh = nil;
                {
                    std::lock_guard<std::mutex> plk(b->pool_mtx);
                    if (!b->free_mtl_bufs.empty()) {
                        fresh = b->free_mtl_bufs.back();
                        b->free_mtl_bufs.pop_back();
                    }
                }
                if (!fresh) {
                    fresh = [g.dev newBufferWithLength:b->length options:MTLResourceStorageModeShared];
                }
                if (!is_discard && b->guest_va) {
                    // Preserve existing unlocked regions when not discarding
                    std::memcpy(fresh.contents, g_mem + b->guest_va, b->length);
                }
                b->mtl_buf = fresh;
                b->dynamic_bound = false;
            }
            if (ppdata) mem_w32(ppdata, b->guest_va + off);
            ret_stdcall(c, 5, S_OK_VAL);
        });
        vt[12] = th(is_ib ? "IB::Unlock" : "VB::Unlock", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.buffers.find(id);
            if (it != g.buffers.end() && it->second->mtl_buf) {
                auto& b = it->second;
                if (!(b->lock_flags & 0x10u)) { // skip D3DLOCK_READONLY
                    uint32_t off = std::min(b->lock_offset, b->length);
                    // On Windows D3D9, Lock() maps the entire underlying buffer, and some
                    // Burnout callers (e.g. SkyDome::CreateMesh at 0x00549074) pass vertex
                    // count instead of byte count as SizeToLock while writing the full buffer.
                    // Only honor lock_size for D3DLOCK_NOOVERWRITE on dynamic buffers (where
                    // the GPU may concurrently read outside [off, off + lock_size)); for all
                    // static buffers and renamed/discarded dynamic locks, upload the full
                    // remaining buffer from guest RAM.
                    const bool partial_noover = ((b->usage & 0x200u) != 0) && ((b->lock_flags & 0x1000u) != 0);
                    uint32_t len = partial_noover
                        ? std::min(b->lock_size ? b->lock_size : b->length, b->length - off)
                        : (b->length - off);
                    if (len > 0) {
                        std::memcpy(static_cast<uint8_t*>(b->mtl_buf.contents) + off, g_mem + b->guest_va + off, len);
                    }
                }
            }
            ret_stdcall(c, 1, S_OK_VAL);
        });
        vt[13] = th(is_ib ? "IB::GetDesc" : "VB::GetDesc", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t pdesc = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.buffers.find(id);
            if (it != g.buffers.end() && pdesc) {
                auto& b = it->second;
                mem_w32(pdesc + 0, b->is_index ? b->fvf_or_fmt : 0u);
                mem_w32(pdesc + 4, b->is_index ? 7u : 6u);
                mem_w32(pdesc + 8, b->usage);
                mem_w32(pdesc + 12, b->pool);
                mem_w32(pdesc + 16, b->length);
                if (!b->is_index) mem_w32(pdesc + 20, b->fvf_or_fmt);
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        return d.create_com_vtable(vt);
    };
    m.vt_vb = make_buf_vtable(false);
    m.vt_ib = make_buf_vtable(true);

    // ---- IDirect3DSurface9 (17 slots) ----
    {
        std::vector<uint32_t> vt(17);
        fill_resource_slots(vt, 1u);
        vt[11] = make_stub("Surface::GetContainer", 3, E_FAIL_VAL);
        vt[12] = th("Surface::GetDesc", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t pdesc = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.surfaces.find(id);
            if (it != g.surfaces.end() && pdesc) {
                auto& s = it->second;
                mem_w32(pdesc + 0, s->d3d_fmt);
                mem_w32(pdesc + 4, 1u); // D3DRTYPE_SURFACE
                mem_w32(pdesc + 8, 0);
                mem_w32(pdesc + 12, 0);
                mem_w32(pdesc + 16, (s->sample_count > 1) ? static_cast<uint32_t>(s->sample_count) : 0u);
                mem_w32(pdesc + 20, 0);
                mem_w32(pdesc + 24, s->width);
                mem_w32(pdesc + 28, s->height);
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[13] = th("Surface::LockRect", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t plocked = stack_arg(c, 1);
            uint32_t prect = stack_arg(c, 2);
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            uint32_t sl = 0, lv = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.surfaces.find(id);
                if (it == g.surfaces.end() || !g.textures.count(it->second->tex_id)) {
                    ret_stdcall(c, 4, D3DERR_INVALIDCALL); return;
                }
                t = g.textures[it->second->tex_id];
                sl = it->second->slice; lv = it->second->level;
            }
            ret_stdcall(c, 4, g.lock_tex_rect(t, sl, lv, plocked, prect, stack_arg(c, 3)));
        });
        vt[14] = th("Surface::UnlockRect", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            uint32_t sl = 0, lv = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.surfaces.find(id);
                if (it != g.surfaces.end() && g.textures.count(it->second->tex_id)) {
                    t = g.textures[it->second->tex_id];
                    sl = it->second->slice; lv = it->second->level;
                }
            }
            if (t) g.upload_texture_staging(t, sl, lv);
            ret_stdcall(c, 1, S_OK_VAL);
        });
        vt[15] = make_stub("Surface::GetDC", 2, E_FAIL_VAL);
        vt[16] = make_stub("Surface::ReleaseDC", 2, S_OK_VAL);
        m.vt_surface = d.create_com_vtable(vt);
    }

    // Helper for BaseTexture slots (11..16)
    auto fill_basetex_slots = [&](std::vector<uint32_t>& vt) {
        vt[11] = make_stub("BaseTex::SetLOD", 2, 0);
        vt[12] = make_stub("BaseTex::GetLOD", 1, 0);
        vt[13] = th("BaseTex::GetLevelCount", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            ret_stdcall(c, 1, g.textures.count(id) ? g.textures[id]->levels : 1u);
        });
        vt[14] = make_stub("BaseTex::SetAutoGenFilterType", 2, S_OK_VAL);
        vt[15] = make_stub("BaseTex::GetAutoGenFilterType", 1, 2);
        vt[16] = th("BaseTex::GenerateMipSubLevels", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.textures.find(id);
            if (it != g.textures.end() && it->second->mtl_tex && it->second->levels > 1 &&
                !is_compressed_format(it->second->d3d_fmt) && !it->second->is_depth &&
                can_mtl_generate_mipmaps(it->second->mtl_tex.pixelFormat)) {
                g.end_render_pass();
                g.ensure_cmd_buf();
                if (g.cmd_buf) {
                    auto bl = [g.cmd_buf blitCommandEncoder];
                    [bl generateMipmapsForTexture:it->second->mtl_tex];
                    [bl endEncoding];
                }
            }
            ret_stdcall(c, 1, S_OK_VAL);
        });
    };

    // ---- IDirect3DTexture9 (22 slots) ----
    {
        std::vector<uint32_t> vt(22);
        fill_resource_slots(vt, 3u);
        fill_basetex_slots(vt);
        vt[17] = th("Tex2D::GetLevelDesc", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            uint32_t pdesc = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pdesc && g.textures.count(id)) {
                auto& t = g.textures[id];
                mem_w32(pdesc + 0, t->d3d_fmt);
                mem_w32(pdesc + 4, 1u);
                mem_w32(pdesc + 8, t->usage);
                mem_w32(pdesc + 12, t->pool);
                mem_w32(pdesc + 16, 0);
                mem_w32(pdesc + 20, 0);
                mem_w32(pdesc + 24, std::max(1u, t->width >> lvl));
                mem_w32(pdesc + 28, std::max(1u, t->height >> lvl));
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[18] = th("Tex2D::GetSurfaceLevel", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            uint32_t ppsurf = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (!g.textures.count(id) || !ppsurf) { ret_stdcall(c, 3, D3DERR_INVALIDCALL); return; }
            mem_w32(ppsurf, g.get_or_create_surface_for_tex(g.textures[id], 0, lvl));
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[19] = th("Tex2D::LockRect", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            uint32_t plocked = stack_arg(c, 2);
            uint32_t prect = stack_arg(c, 3);
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.textures.find(id);
                if (it == g.textures.end()) { ret_stdcall(c, 5, D3DERR_INVALIDCALL); return; }
                t = it->second;
            }
            ret_stdcall(c, 5, g.lock_tex_rect(t, 0, lvl, plocked, prect, stack_arg(c, 4)));
        });
        vt[20] = th("Tex2D::UnlockRect", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.textures.find(id);
                if (it != g.textures.end()) t = it->second;
            }
            if (t) g.upload_texture_staging(t, 0, lvl);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[21] = make_stub("Tex2D::AddDirtyRect", 2, S_OK_VAL);
        m.vt_tex2d = d.create_com_vtable(vt);
    }

    // ---- IDirect3DCubeTexture9 (22 slots) ----
    {
        std::vector<uint32_t> vt(22);
        fill_resource_slots(vt, 5u);
        fill_basetex_slots(vt);
        vt[17] = th("TexCube::GetLevelDesc", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            uint32_t pdesc = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pdesc && g.textures.count(id)) {
                auto& t = g.textures[id];
                uint32_t e = std::max(1u, t->width >> lvl);
                mem_w32(pdesc + 0, t->d3d_fmt); mem_w32(pdesc + 4, 1u);
                mem_w32(pdesc + 8, t->usage);   mem_w32(pdesc + 12, t->pool);
                mem_w32(pdesc + 16, 0);         mem_w32(pdesc + 20, 0);
                mem_w32(pdesc + 24, e);         mem_w32(pdesc + 28, e);
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[18] = th("TexCube::GetCubeMapSurface", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t face = stack_arg(c, 1);
            uint32_t lvl = stack_arg(c, 2);
            uint32_t ppsurf = stack_arg(c, 3);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (!g.textures.count(id) || !ppsurf || face >= 6) { ret_stdcall(c, 4, D3DERR_INVALIDCALL); return; }
            mem_w32(ppsurf, g.get_or_create_surface_for_tex(g.textures[id], face, lvl));
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[19] = th("TexCube::LockRect", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t face = stack_arg(c, 1);
            uint32_t lvl = stack_arg(c, 2);
            uint32_t plocked = stack_arg(c, 3);
            uint32_t prect = stack_arg(c, 4);
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.textures.find(id);
                if (it == g.textures.end() || face >= 6) { ret_stdcall(c, 6, D3DERR_INVALIDCALL); return; }
                t = it->second;
            }
            ret_stdcall(c, 6, g.lock_tex_rect(t, face, lvl, plocked, prect, stack_arg(c, 5)));
        });
        vt[20] = th("TexCube::UnlockRect", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t face = stack_arg(c, 1);
            uint32_t lvl = stack_arg(c, 2);
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.textures.find(id);
                if (it != g.textures.end() && face < 6) t = it->second;
            }
            if (t) g.upload_texture_staging(t, face, lvl);
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[21] = make_stub("TexCube::AddDirtyRect", 3, S_OK_VAL);
        m.vt_texcube = d.create_com_vtable(vt);
    }

    // ---- IDirect3DVolumeTexture9 (22 slots) ----
    {
        std::vector<uint32_t> vt(22);
        fill_resource_slots(vt, 4u);
        fill_basetex_slots(vt);
        vt[17] = th("TexVol::GetLevelDesc", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            uint32_t pdesc = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pdesc && g.textures.count(id)) {
                auto& t = g.textures[id];
                mem_w32(pdesc + 0, t->d3d_fmt);
                mem_w32(pdesc + 4, 2u);
                mem_w32(pdesc + 8, t->usage);
                mem_w32(pdesc + 12, t->pool);
                mem_w32(pdesc + 16, std::max(1u, t->width >> lvl));
                mem_w32(pdesc + 20, std::max(1u, t->height >> lvl));
                mem_w32(pdesc + 24, std::max(1u, t->depth >> lvl));
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[18] = make_stub("TexVol::GetVolumeLevel", 3, E_FAIL_VAL);
        vt[19] = th("TexVol::LockBox", [](X86Context* c) {
            // (this, Level, D3DLOCKED_BOX* pLockedVolume, const D3DBOX* pBox, DWORD Flags)
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            uint32_t pbox = stack_arg(c, 2);
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.textures.find(id);
                if (it == g.textures.end() || !pbox) { ret_stdcall(c, 5, D3DERR_INVALIDCALL); return; }
                t = it->second;
            }
            std::lock_guard<std::mutex> slk(t->staging_mtx);
            auto& st = t->staging[lvl];
            if (!st.guest_va) {
                uint32_t w = std::max(1u, t->width >> lvl);
                uint32_t h = std::max(1u, t->height >> lvl);
                uint32_t dp = std::max(1u, t->depth >> lvl);
                st.pitch = d3d_format_pitch(t->d3d_fmt, w);
                st.slice_pitch = st.pitch * d3d_format_slice_height(t->d3d_fmt, h);
                st.size = std::max(16u, st.slice_pitch * dp);
                st.guest_va = GuestMemory::instance().heap_alloc(st.size, true);
            }
            mem_w32(pbox + 0, st.pitch);
            mem_w32(pbox + 4, st.slice_pitch);
            mem_w32(pbox + 8, st.guest_va);
            ret_stdcall(c, 5, S_OK_VAL);
        });
        vt[20] = th("TexVol::UnlockBox", [](X86Context* c) {
            uint32_t id = get_com_id(stack_arg(c, 0));
            uint32_t lvl = stack_arg(c, 1);
            auto& g = g_d3d();
            std::shared_ptr<TextureObj> t;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.textures.find(id);
                if (it != g.textures.end()) t = it->second;
            }
            if (t) g.upload_texture_staging(t, 0, lvl);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[21] = make_stub("TexVol::AddDirtyBox", 2, S_OK_VAL);
        m.vt_texvol = d.create_com_vtable(vt);
    }

    // ---- IDirect3DDevice9 (119 slots: 0..118) ----
    {
        std::vector<uint32_t> vt(119);
        vt[0] = make_stub("Dev::QI", 3, S_OK_VAL);
        vt[1] = make_stub("Dev::AddRef", 1, 2);
        vt[2] = make_stub("Dev::Release", 1, 1);
        vt[3] = make_stub("Dev::TestCooperativeLevel", 1, S_OK_VAL);
        vt[4] = make_stub("Dev::GetAvailableTextureMem", 1, 1024u * 1024u * 1024u);
        vt[5] = make_stub("Dev::EvictManagedResources", 1, S_OK_VAL);
        vt[6] = th("Dev::GetDirect3D", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1); if (pp) mem_w32(pp, g_d3d().d3d9_va);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[7] = th("Dev::GetDeviceCaps", [](X86Context* c) {
            write_d3dcaps9(stack_arg(c, 1));
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[8] = th("Dev::GetDisplayMode", [](X86Context* c) {
            uint32_t pm = stack_arg(c, 2);
            if (pm) {
                mem_w32(pm + 0, g_d3d().bb_width);
                mem_w32(pm + 4, g_d3d().bb_height);
                mem_w32(pm + 8, 60);
                mem_w32(pm + 12, D3DFMT_X8R8G8B8);
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[9] = th("Dev::GetCreationParameters", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1);
            if (p) { mem_w32(p, 0); mem_w32(p + 4, 1); mem_w32(p + 8, g_d3d().focus_hwnd); mem_w32(p + 12, 0x40); }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[10] = make_stub("Dev::SetCursorProperties", 4, S_OK_VAL);
        vt[11] = make_stub("Dev::SetCursorPosition", 4, S_OK_VAL);
        vt[12] = make_stub("Dev::ShowCursor", 2, 1);
        vt[13] = make_stub("Dev::CreateAdditionalSwapChain", 3, E_FAIL_VAL);
        vt[14] = make_stub("Dev::GetSwapChain", 3, E_FAIL_VAL);
        vt[15] = make_stub("Dev::GetNumberOfSwapChains", 1, 1);
        vt[16] = th("Dev::Reset", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            g.end_render_pass();
            if (pp) {
                uint32_t w = mem_r32(pp + 0), h = mem_r32(pp + 4);
                uint32_t ms_type = mem_r32(pp + 16);
                uint8_t ms = normalize_sample_count(g.dev, ms_type);
                if (w > 0 && h > 0) {
                    g.create_backbuffers(w, h, ms);
                    std::fprintf(stderr, "[D3D9/Metal] Dev::Reset(%ux%u, MSAA=%ux)\n", w, h, g.bb_sample_count);
                }
            }
            g.init_default_render_states();
            for (int i = 0; i < 16; ++i) { g.cur_tex_va[i] = 0; g.cur_tex_obj[i].reset(); }
            for (int i = 0; i < 8; ++i) { g.streams[i] = {}; if (i < 4) g.cur_vb_obj[i].reset(); }
            g.cur_ib_va = 0; g.cur_ib_obj.reset();
            g.cur_vs_va = 0; g.cur_vs_obj.reset();
            g.cur_ps_va = 0; g.cur_ps_obj.reset();
            g.cur_vdecl_va = 0; g.cur_vdecl_obj.reset();
            g.cur_fvf = 0;
            g.pending_clear_color = g.pending_clear_depth = g.pending_clear_stencil = false;
            g.pso_dirty = g.ds_dirty = g.vs_const_dirty = g.ps_const_dirty = g.ps_state_dirty = true;
            g.smp_dirty_mask = 0xFFFFu;
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[17] = th("Dev::Present", [](X86Context* c) {
            @autoreleasepool {
                auto& g = g_d3d();
                CAMetalLayer* layer = nil;
                bool want_drawable = false;
                {
                    std::lock_guard<std::mutex> lk(g.mtx);
                    g.end_render_pass();
                    layer = g.metal_layer;
                    if (layer && (layer.drawableSize.width != g.bb_width || layer.drawableSize.height != g.bb_height)) {
                        layer.drawableSize = CGSizeMake(g.bb_width, g.bb_height);
                    }
                    want_drawable = (g.dev && layer && g.textures.count(g.bb_tex_id));
                }
                // Acquire CAMetalDrawable OUTSIDE g.mtx so VSync never blocks background TRK_UNIT streaming threads!
                bool track_wait = (g.perf_enabled || g.perf_dump_active);
                uint64_t wait_t0 = track_wait ? g.perf_now_ns() : 0ULL;
                id<CAMetalDrawable> drawable = want_drawable ? [layer nextDrawable] : nil;
                uint64_t drawable_wait_ns = track_wait ? (g.perf_now_ns() - wait_t0) : 0ULL;

                bool committed_cb = false;
                dispatch_semaphore_t sema_to_wait = nullptr;
                {
                    std::lock_guard<std::mutex> lk(g.mtx);
                    auto attach_completion_and_commit = [&]() {
                        if (!g.cmd_buf) return;
                        auto retired = std::make_shared<std::vector<std::pair<std::shared_ptr<BufferObj>, id<MTLBuffer>>>>(std::move(g.retired_bufs));
                        auto retired_b = std::make_shared<std::vector<std::shared_ptr<BufferObj>>>(std::move(g.retired_buf_objs));
                        auto retired_t = std::make_shared<std::vector<std::shared_ptr<TextureObj>>>(std::move(g.retired_tex_objs));
                        auto retired_ov = std::make_shared<std::vector<id<MTLBuffer>>>(std::move(g.retired_overflow_bufs));
                        g.retired_bufs.clear();
                        g.retired_buf_objs.clear();
                        g.retired_tex_objs.clear();
                        g.retired_overflow_bufs.clear();
                        dispatch_semaphore_t sema = g.frame_sema;
                        [g.cmd_buf addCompletedHandler:^(id<MTLCommandBuffer> /*cb*/) {
                            for (auto& kv : *retired) {
                                std::lock_guard<std::mutex> plk(kv.first->pool_mtx);
                                if (kv.first->free_mtl_bufs.size() < 16) {
                                    kv.first->free_mtl_bufs.push_back(kv.second);
                                }
                            }
                            retired_b->clear();
                            retired_t->clear();
                            retired_ov->clear();
                            if (sema) {
                                dispatch_semaphore_signal(sema);
                            }
                        }];
                        [g.cmd_buf commit];
                        g.cmd_buf = nil;
                        committed_cb = true;
                        sema_to_wait = sema;
                    };
                    if (drawable && drawable.texture && g.textures.count(g.bb_tex_id)) {
                        auto bb = g.textures[g.bb_tex_id];
                        g.blit_texture(bb->mtl_tex, 0, 0, 0, 0, 1, 1,
                                       drawable.texture, 0, 0, 0, 0, 1, 1, true, true);
                        g.ensure_cmd_buf();
                        if (g.cmd_buf) {
                            [g.cmd_buf presentDrawable:drawable];
                        }
                        attach_completion_and_commit();
                    } else {
                        attach_completion_and_commit();
                    }
                    g.frame_count++;
                    if (g_perf_requested.exchange(false)) {
                        g.perf_dump_active = true;
                        g.perf_start_window(true);
                        std::fprintf(stderr, "[PERF] Live 120-frame performance + 500Hz PC hotspot capture started (Cmd+Shift+P)...\n");
                    } else if (g.perf_enabled || g.perf_dump_active) {
                        uint64_t now_ns = g.perf_now_ns();
                        if (g.perf_last_frame_ns > 0 && now_ns > g.perf_last_frame_ns) {
                            g.perf_frame_ms.push_back(static_cast<double>(now_ns - g.perf_last_frame_ns) * 1e-6);
                        }
                        g.perf_last_frame_ns = now_ns;
                        g.perf_win_present_wait_ns += drawable_wait_ns;
                        g.perf_win_pacer_sleep_ns += g_pacer_sleep_ns.exchange(0, std::memory_order_relaxed);
                        g.perf_win_frames++;
                        if (g.perf_win_frames >= 120) {
                            bool save_file = g.perf_dump_active;
                            g.perf_finish_window(save_file);
                            g.perf_dump_active = false;
                            if (g.perf_enabled) g.perf_start_window();
                        }
                    }
                    if (g.inspect_active) {
                        // Ensure all GPU work for this inspected frame finished before PNG readback
                        if (g.dev && g.queue) {
                            id<MTLCommandBuffer> sync_cb = [g.queue commandBuffer];
                            [sync_cb commit];
                            [sync_cb waitUntilCompleted];
                        }
                        g.inspect_finish_frame();
                    }
                    // Arm live frame inspector for the next frame on Cmd+Shift+D or BP_INSPECT_FRAME=<N>
                    static uint64_t s_env_inspect_frame = []() -> uint64_t {
                        const char* s = std::getenv("BP_INSPECT_FRAME");
                        return (s && s[0]) ? std::strtoull(s, nullptr, 10) : 0ULL;
                    }();
                    if (g_inspect_requested.exchange(false) ||
                        (s_env_inspect_frame > 0 && g.frame_count + 1 == s_env_inspect_frame)) {
                        g.inspect_begin_frame(g.frame_count + 1);
                    }
                    if (g.frame_count <= 5 || g.frame_count == 15 || g.frame_count == 30 ||
                        g.frame_count == 60 || (g.frame_count % 120) == 0) {
                        std::fprintf(stderr, "[D3D9/Metal] Presented frame #%llu (draws=%llu, shaders=%zu, psos=%zu)\n",
                                     static_cast<unsigned long long>(g.frame_count),
                                     static_cast<unsigned long long>(g.draw_count),
                                     g.compiled_shaders.size(), g.pso_cache.size());
                    }
                    struct DumpCfg {
                        std::string dir;
                        uint64_t start = 9000, end = 12000, step = 300;
                    };
                    static const DumpCfg s_dump = []() {
                        DumpCfg cfg;
                        if (const char* d = std::getenv("BP_DUMP_FRAME_DIR")) cfg.dir = d;
                        if (const char* s = std::getenv("BP_DUMP_START")) cfg.start = std::strtoull(s, nullptr, 10);
                        if (const char* s = std::getenv("BP_DUMP_END"))   cfg.end   = std::strtoull(s, nullptr, 10);
                        if (const char* s = std::getenv("BP_DUMP_STEP"))  cfg.step  = std::max<uint64_t>(1, std::strtoull(s, nullptr, 10));
                        return cfg;
                    }();
                    const char* dump_dir = s_dump.dir.c_str();
                    uint64_t dump_start = s_dump.start, dump_end = s_dump.end, dump_step = s_dump.step;
                    if (dump_dir && dump_dir[0] && g.dev && g.textures.count(g.bb_tex_id) &&
                        (g.frame_count >= dump_start && g.frame_count <= dump_end &&
                         ((g.frame_count - dump_start) % dump_step == 0))) {
                        auto bb = g.textures[g.bb_tex_id];
                        if (bb && bb->mtl_tex) {
                            uint32_t w = bb->width, h = bb->height;
                            id<MTLTexture> read_tex = bb->mtl_tex;
                            if (read_tex.sampleCount > 1) {
                                MTLTextureDescriptor* rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:read_tex.pixelFormat
                                                                                                               width:w height:h mipmapped:NO];
                                rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                                rtd.storageMode = MTLStorageModePrivate;
                                id<MTLTexture> resolved = [g.dev newTextureWithDescriptor:rtd];
                                if (resolved) {
                                    id<MTLCommandBuffer> rcb = [g.queue commandBuffer];
                                    MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                                    rpd.colorAttachments[0].texture = read_tex;
                                    rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
                                    rpd.colorAttachments[0].storeAction = MTLStoreActionStoreAndMultisampleResolve;
                                    rpd.colorAttachments[0].resolveTexture = resolved;
                                    id<MTLRenderCommandEncoder> renc = [rcb renderCommandEncoderWithDescriptor:rpd];
                                    [renc endEncoding];
                                    [rcb commit];
                                    [rcb waitUntilCompleted];
                                    read_tex = resolved;
                                }
                            }
                            id<MTLBuffer> readback = [g.dev newBufferWithLength:(w * h * 4u) options:MTLResourceStorageModeShared];
                            id<MTLCommandBuffer> cb = [g.queue commandBuffer];
                            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                            [bl copyFromTexture:read_tex sourceSlice:0 sourceLevel:0
                                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                                       toBuffer:readback destinationOffset:0
                              destinationBytesPerRow:(w * 4u) destinationBytesPerImage:(w * h * 4u)];
                            [bl endEncoding];
                            [cb commit];
                            [cb waitUntilCompleted];
                            char path[512];
                            std::snprintf(path, sizeof(path), "%s/frame_%04llu.ppm", dump_dir,
                                          static_cast<unsigned long long>(g.frame_count));
                            FILE* fp = std::fopen(path, "wb");
                            if (fp) {
                                std::fprintf(fp, "P6\n%u %u\n255\n", w, h);
                                const uint8_t* p = static_cast<const uint8_t*>(readback.contents);
                                std::vector<uint8_t> rgb(w * h * 3u);
                                for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
                                    rgb[i * 3 + 0] = p[i * 4 + 2];
                                    rgb[i * 3 + 1] = p[i * 4 + 1];
                                    rgb[i * 3 + 2] = p[i * 4 + 0];
                                }
                                std::fwrite(rgb.data(), 1, rgb.size(), fp);
                                std::fclose(fp);
                                std::fprintf(stderr, "[D3D9/Metal] Captured %s (%ux%u)\n", path, w, h);
                            }
                        }
                    }
                    if ((g.frame_count % 60) == 0 &&
                        g.archive_dirty.load(std::memory_order_relaxed) &&
                        (g.perf_now_ns() - g.archive_last_add_ns.load(std::memory_order_relaxed)) > 2000000000ULL) {
                        g.flush_binary_archive(true);
                    }
                    g.draw_count = 0;
                    if (committed_cb) {
                        g.ring_frame = (g.ring_frame + 1) % 3;
                        g.ring_off = 0;
                    }
                }
                // Wait for oldest in-flight ring slot OUTSIDE g.mtx so streaming threads never stall!
                if (committed_cb && sema_to_wait) {
                    uint64_t s_t0 = track_wait ? g.perf_now_ns() : 0ULL;
                    dispatch_semaphore_wait(sema_to_wait, DISPATCH_TIME_FOREVER);
                    if (track_wait) g.perf_win_present_wait_ns += (g.perf_now_ns() - s_t0);
                }
            }
            ret_stdcall(c, 5, S_OK_VAL);
        });
        vt[18] = th("Dev::GetBackBuffer", [](X86Context* c) {
            // (this, SwapChain, BackBuffer, Type, ppBackBuffer)
            uint32_t pp = stack_arg(c, 4);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp) {
                mem_w32(pp, g.bb_surf_va);
                if (auto s = g.get_surface(g.bb_surf_va)) s->ref_count++;
            }
            ret_stdcall(c, 5, S_OK_VAL);
        });
        vt[19] = th("Dev::GetRasterStatus", [](X86Context* c) {
            uint32_t p = stack_arg(c, 2);
            if (p) { mem_w32(p, 0); mem_w32(p + 4, 0); }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[20] = make_stub("Dev::SetDialogBoxMode", 2, S_OK_VAL);
        vt[21] = th("Dev::SetGammaRamp", [](X86Context* c) {
            uint32_t pramp = stack_arg(c, 3);
            if (pramp) {
                auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
                std::memcpy(g.gamma_ramp, g_mem + pramp, sizeof(g.gamma_ramp));
                bool custom = false;
                uint8_t lut[256 * 4];
                for (int i = 0; i < 256; ++i) {
                    uint8_t r = static_cast<uint8_t>(g.gamma_ramp[0][i] >> 8);
                    uint8_t gr = static_cast<uint8_t>(g.gamma_ramp[1][i] >> 8);
                    uint8_t b = static_cast<uint8_t>(g.gamma_ramp[2][i] >> 8);
                    if (r != i || gr != i || b != i) custom = true;
                    lut[i * 4 + 0] = r;
                    lut[i * 4 + 1] = gr;
                    lut[i * 4 + 2] = b;
                    lut[i * 4 + 3] = 255;
                }
                g.gamma_ramp_custom = custom;
                if (g.gamma_lut_tex) {
                    [g.gamma_lut_tex replaceRegion:MTLRegionMake2D(0, 0, 256, 1) mipmapLevel:0 withBytes:lut bytesPerRow:256 * 4];
                }
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[22] = th("Dev::GetGammaRamp", [](X86Context* c) {
            uint32_t pramp = stack_arg(c, 2);
            if (pramp) {
                auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
                std::memcpy(g_mem + pramp, g.gamma_ramp, sizeof(g.gamma_ramp));
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });

        // 23: CreateTexture(this, W, H, Levels, Usage, Format, Pool, ppTexture, pSharedHandle)
        vt[23] = th("Dev::CreateTexture", [](X86Context* c) {
            uint32_t w = std::max(1u, stack_arg(c, 1));
            uint32_t h = std::max(1u, stack_arg(c, 2));
            uint32_t levels = stack_arg(c, 3);
            uint32_t usage = stack_arg(c, 4);
            uint32_t fmt = stack_arg(c, 5);
            uint32_t pool = stack_arg(c, 6);
            uint32_t pptex = stack_arg(c, 7);

            uint32_t max_levels = 1;
            { uint32_t mx = std::max(w, h); while (mx > 1) { mx >>= 1; max_levels++; } }
            levels = (levels == 0) ? max_levels : std::min(levels, max_levels);

            auto& g = g_d3d();
            auto t = std::make_shared<TextureObj>();
            t->kind = 0;
            t->width = w; t->height = h; t->depth = 1;
            t->levels = levels; t->usage = usage; t->d3d_fmt = fmt; t->pool = pool;
            t->is_null_rt = (fmt == D3DFMT_NULL);
            t->is_depth = is_depth_format(fmt);

            id<MTLDevice> dev = g.dev;
            if (dev && !t->is_null_rt) {
                MTLPixelFormat mf = d3d_to_mtl_format(fmt);
                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mf width:w height:h mipmapped:(levels > 1)];
                td.mipmapLevelCount = levels;
                MTLTextureUsage mu = MTLTextureUsageShaderRead;
                if (((usage & 1u) || (usage & 2u) || t->is_depth) && is_mtl_format_renderable(mf)) mu |= MTLTextureUsageRenderTarget;
                if (srgb_view_format_for(mf) != MTLPixelFormatInvalid) mu |= MTLTextureUsagePixelFormatView;
                td.usage = mu;
                td.storageMode = (pool != 2u && (t->is_depth || (usage & 1u) || (usage & 2u))) ? MTLStorageModePrivate : MTLStorageModeShared;
                MTLTextureSwizzleChannels sw{};
                if ((td.usage & MTLTextureUsageRenderTarget) && get_d3d_swizzle(fmt, sw)) {
                    t->needs_swizzle_view = true;
                }
                apply_d3d_swizzle(td, fmt);
                t->mtl_tex = [dev newTextureWithDescriptor:td];
            }
            uint32_t com_va = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                t->obj_id = g.next_id++;
                g.textures[t->obj_id] = t;
                com_va = alloc_com_obj(g.vt_tex2d, t->obj_id);
            }
            if (pptex) mem_w32(pptex, com_va);
            ret_stdcall(c, 9, S_OK_VAL);
        });

        // 24: CreateVolumeTexture(this, W, H, D, Levels, Usage, Format, Pool, ppVolTex, pSharedHandle)
        vt[24] = th("Dev::CreateVolumeTexture", [](X86Context* c) {
            uint32_t w = std::max(1u, stack_arg(c, 1));
            uint32_t h = std::max(1u, stack_arg(c, 2));
            uint32_t dp = std::max(1u, stack_arg(c, 3));
            uint32_t levels = stack_arg(c, 4);
            uint32_t usage = stack_arg(c, 5);
            uint32_t fmt = stack_arg(c, 6);
            uint32_t pool = stack_arg(c, 7);
            uint32_t pptex = stack_arg(c, 8);
            uint32_t max_levels = 1;
            { uint32_t mx = std::max({w, h, dp}); while (mx > 1) { mx >>= 1; max_levels++; } }
            levels = (levels == 0) ? max_levels : std::min(levels, max_levels);

            auto& g = g_d3d();
            auto t = std::make_shared<TextureObj>();
            t->kind = 2;
            t->width = w; t->height = h; t->depth = dp;
            t->levels = levels; t->usage = usage; t->d3d_fmt = fmt; t->pool = pool;
            id<MTLDevice> dev = g.dev;
            if (dev) {
                MTLPixelFormat mf = d3d_to_mtl_format(fmt);
                MTLTextureDescriptor* td = [[MTLTextureDescriptor alloc] init];
                td.textureType = MTLTextureType3D;
                td.pixelFormat = mf;
                td.width = w; td.height = h; td.depth = dp;
                td.mipmapLevelCount = levels;
                MTLTextureUsage mu = MTLTextureUsageShaderRead;
                if (srgb_view_format_for(mf) != MTLPixelFormatInvalid) mu |= MTLTextureUsagePixelFormatView;
                td.usage = mu;
                td.storageMode = MTLStorageModeShared;
                apply_d3d_swizzle(td, fmt);
                t->mtl_tex = [dev newTextureWithDescriptor:td];
            }
            uint32_t com_va = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                t->obj_id = g.next_id++;
                g.textures[t->obj_id] = t;
                com_va = alloc_com_obj(g.vt_texvol, t->obj_id);
            }
            if (pptex) mem_w32(pptex, com_va);
            ret_stdcall(c, 10, S_OK_VAL);
        });

        // 25: CreateCubeTexture(this, EdgeLen, Levels, Usage, Format, Pool, ppCubeTex, pSharedHandle)
        vt[25] = th("Dev::CreateCubeTexture", [](X86Context* c) {
            uint32_t edge = std::max(1u, stack_arg(c, 1));
            uint32_t levels = stack_arg(c, 2);
            uint32_t usage = stack_arg(c, 3);
            uint32_t fmt = stack_arg(c, 4);
            uint32_t pool = stack_arg(c, 5);
            uint32_t pptex = stack_arg(c, 6);
            uint32_t max_levels = 1;
            { uint32_t mx = edge; while (mx > 1) { mx >>= 1; max_levels++; } }
            levels = (levels == 0) ? max_levels : std::min(levels, max_levels);
            auto& g = g_d3d();
            auto t = std::make_shared<TextureObj>();
            t->kind = 1;
            t->width = edge; t->height = edge; t->depth = 1;
            t->levels = levels; t->usage = usage; t->d3d_fmt = fmt; t->pool = pool;
            id<MTLDevice> dev = g.dev;
            if (dev) {
                MTLPixelFormat mf = d3d_to_mtl_format(fmt);
                MTLTextureDescriptor* td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:mf size:edge mipmapped:(levels > 1)];
                td.mipmapLevelCount = levels;
                MTLTextureUsage mu = MTLTextureUsageShaderRead;
                if ((usage & 1u) && is_mtl_format_renderable(mf)) mu |= MTLTextureUsageRenderTarget;
                if (srgb_view_format_for(mf) != MTLPixelFormatInvalid) mu |= MTLTextureUsagePixelFormatView;
                td.usage = mu;
                td.storageMode = (usage & 1u) ? MTLStorageModePrivate : MTLStorageModeShared;
                MTLTextureSwizzleChannels sw{};
                if ((td.usage & MTLTextureUsageRenderTarget) && get_d3d_swizzle(fmt, sw)) {
                    t->needs_swizzle_view = true;
                }
                apply_d3d_swizzle(td, fmt);
                t->mtl_tex = [dev newTextureWithDescriptor:td];
            }
            uint32_t com_va = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                t->obj_id = g.next_id++;
                g.textures[t->obj_id] = t;
                com_va = alloc_com_obj(g.vt_texcube, t->obj_id);
            }
            if (pptex) mem_w32(pptex, com_va);
            ret_stdcall(c, 8, S_OK_VAL);
        });

        // 26: CreateVertexBuffer(this, Length, Usage, FVF, Pool, ppVB, pSharedHandle)
        vt[26] = th("Dev::CreateVertexBuffer", [](X86Context* c) {
            uint32_t len = std::max(16u, stack_arg(c, 1));
            uint32_t usage = stack_arg(c, 2);
            uint32_t fvf = stack_arg(c, 3);
            uint32_t pool = stack_arg(c, 4);
            uint32_t ppvb = stack_arg(c, 5);
            auto& g = g_d3d();
            auto b = std::make_shared<BufferObj>();
            b->is_index = false;
            b->length = len; b->usage = usage; b->fvf_or_fmt = fvf; b->pool = pool;
            b->guest_va = GuestMemory::instance().heap_alloc(len, true);
            id<MTLDevice> dev = g.dev;
            if (dev) b->mtl_buf = [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
            uint32_t com_va = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                b->obj_id = g.next_id++;
                g.buffers[b->obj_id] = b;
                com_va = alloc_com_obj(g.vt_vb, b->obj_id);
            }
            if (ppvb) mem_w32(ppvb, com_va);
            ret_stdcall(c, 7, S_OK_VAL);
        });

        // 27: CreateIndexBuffer(this, Length, Usage, Format, Pool, ppIB, pSharedHandle)
        vt[27] = th("Dev::CreateIndexBuffer", [](X86Context* c) {
            uint32_t len = std::max(16u, stack_arg(c, 1));
            uint32_t usage = stack_arg(c, 2);
            uint32_t fmt = stack_arg(c, 3);
            uint32_t pool = stack_arg(c, 4);
            uint32_t ppib = stack_arg(c, 5);
            auto& g = g_d3d();
            auto b = std::make_shared<BufferObj>();
            b->is_index = true;
            b->length = len; b->usage = usage; b->fvf_or_fmt = fmt; b->pool = pool;
            b->guest_va = GuestMemory::instance().heap_alloc(len, true);
            id<MTLDevice> dev = g.dev;
            if (dev) b->mtl_buf = [dev newBufferWithLength:len options:MTLResourceStorageModeShared];
            uint32_t com_va = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                b->obj_id = g.next_id++;
                g.buffers[b->obj_id] = b;
                com_va = alloc_com_obj(g.vt_ib, b->obj_id);
            }
            if (ppib) mem_w32(ppib, com_va);
            ret_stdcall(c, 7, S_OK_VAL);
        });

        // 28: CreateRenderTarget / 29: CreateDepthStencilSurface / 36: CreateOffscreenPlainSurface
        auto make_standalone_surf = [](uint32_t w, uint32_t h, uint32_t fmt, uint32_t ms_type, bool is_ds, bool is_rt, bool lockable, uint32_t ppsurf) {
            auto& g = g_d3d();
            auto t = std::make_shared<TextureObj>();
            t->kind = 3;
            t->width = std::max(1u, w); t->height = std::max(1u, h);
            t->d3d_fmt = fmt;
            t->is_null_rt = (fmt == D3DFMT_NULL);
            t->is_depth = is_ds || is_depth_format(fmt);
            id<MTLDevice> dev = g.dev;
            uint8_t sc = (t->is_null_rt || fmt == D3DFMT_INTZ || !is_rt) ? 1 : normalize_sample_count(dev, ms_type);
            t->sample_count = sc;
            if (dev && !t->is_null_rt) {
                MTLPixelFormat mf = d3d_to_mtl_format(fmt);
                MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mf
                                                                                              width:t->width height:t->height mipmapped:NO];
                if (sc > 1) {
                    td.textureType = MTLTextureType2DMultisample;
                    td.sampleCount = sc;
                }
                MTLTextureUsage mu = MTLTextureUsageShaderRead;
                if ((is_rt || t->is_depth) && is_mtl_format_renderable(mf)) mu |= MTLTextureUsageRenderTarget;
                if (!t->is_depth && srgb_view_format_for(mf) != MTLPixelFormatInvalid) mu |= MTLTextureUsagePixelFormatView;
                td.usage = mu;
                // Metal requires MTLStorageModePrivate for MTLTextureType2DMultisample
                td.storageMode = (lockable && sc == 1) ? MTLStorageModeShared : MTLStorageModePrivate;
                MTLTextureSwizzleChannels sw{};
                if ((td.usage & MTLTextureUsageRenderTarget) && get_d3d_swizzle(fmt, sw)) {
                    t->needs_swizzle_view = true;
                }
                apply_d3d_swizzle(td, fmt);
                t->mtl_tex = [dev newTextureWithDescriptor:td];
            }
            uint32_t sva = 0;
            {
                std::lock_guard<std::mutex> lk(g.mtx);
                t->obj_id = g.next_id++;
                g.textures[t->obj_id] = t;
                sva = g.get_or_create_surface_for_tex(t, 0, 0);
            }
            if (ppsurf) mem_w32(ppsurf, sva);
        };
        vt[28] = th("Dev::CreateRenderTarget", [make_standalone_surf](X86Context* c) {
            make_standalone_surf(stack_arg(c, 1), stack_arg(c, 2), stack_arg(c, 3), stack_arg(c, 4), false, true, stack_arg(c, 6) != 0, stack_arg(c, 7));
            ret_stdcall(c, 9, S_OK_VAL);
        });
        vt[29] = th("Dev::CreateDepthStencilSurface", [make_standalone_surf](X86Context* c) {
            make_standalone_surf(stack_arg(c, 1), stack_arg(c, 2), stack_arg(c, 3), stack_arg(c, 4), true, true, false, stack_arg(c, 7));
            ret_stdcall(c, 9, S_OK_VAL);
        });
        // 30: UpdateSurface(this, pSourceSurface, pSourceRect, pDestinationSurface, pDestPoint)
        vt[30] = th("Dev::UpdateSurface", [](X86Context* c) {
            uint32_t src_va = stack_arg(c, 1), srect_va = stack_arg(c, 2);
            uint32_t dst_va = stack_arg(c, 3), dpt_va = stack_arg(c, 4);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto ss = g.get_surface(src_va), ds = g.get_surface(dst_va);
            if (ss && ds && g.textures.count(ss->tex_id) && g.textures.count(ds->tex_id)) {
                auto st = g.textures[ss->tex_id], dt = g.textures[ds->tex_id];
                if (st->mtl_tex && dt->mtl_tex && st->mtl_tex.pixelFormat == dt->mtl_tex.pixelFormat) {
                    uint32_t sx = 0, sy = 0, sw = ss->width, sh = ss->height;
                    uint32_t dx = 0, dy = 0;
                    if (srect_va) {
                        sx = mem_r32(srect_va + 0); sy = mem_r32(srect_va + 4);
                        uint32_t sr = mem_r32(srect_va + 8), sb = mem_r32(srect_va + 12);
                        if (sr > sx) sw = std::min(sw - sx, sr - sx);
                        if (sb > sy) sh = std::min(sh - sy, sb - sy);
                    }
                    if (dpt_va) {
                        dx = mem_r32(dpt_va + 0); dy = mem_r32(dpt_va + 4);
                    }
                    sw = std::min(sw, ds->width > dx ? ds->width - dx : 0u);
                    sh = std::min(sh, ds->height > dy ? ds->height - dy : 0u);
                    if (sw > 0 && sh > 0) {
                        g.end_render_pass();
                        g.ensure_cmd_buf();
                        if (g.cmd_buf) {
                            auto bl = [g.cmd_buf blitCommandEncoder];
                            [bl copyFromTexture:st->mtl_tex sourceSlice:ss->slice sourceLevel:ss->level
                                   sourceOrigin:MTLOriginMake(sx, sy, 0) sourceSize:MTLSizeMake(sw, sh, 1)
                                      toTexture:dt->mtl_tex destinationSlice:ds->slice destinationLevel:ds->level
                              destinationOrigin:MTLOriginMake(dx, dy, 0)];
                            [bl endEncoding];
                        }
                    }
                }
            }
            ret_stdcall(c, 5, S_OK_VAL);
        });
        // 31: UpdateTexture(this, pSourceTexture, pDestinationTexture)
        vt[31] = th("Dev::UpdateTexture", [](X86Context* c) {
            uint32_t src_va = stack_arg(c, 1), dst_va = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto st = g.get_texture(src_va), dt = g.get_texture(dst_va);
            if (st && dt && st->mtl_tex && dt->mtl_tex && st->mtl_tex.pixelFormat == dt->mtl_tex.pixelFormat) {
                // D3D9 spec: if src has more mip levels than dst, start copying from the matching top mip
                uint32_t src_lvl_off = 0;
                while (src_lvl_off + 1 < st->levels &&
                       (std::max(1u, st->width >> src_lvl_off) > dt->width ||
                        std::max(1u, st->height >> src_lvl_off) > dt->height)) {
                    src_lvl_off++;
                }
                uint32_t n_lvls = std::min(st->levels - src_lvl_off, dt->levels);
                uint32_t n_slices = (st->kind == 1 && dt->kind == 1) ? 6u : 1u;
                g.end_render_pass();
                g.ensure_cmd_buf();
                if (g.cmd_buf) {
                    auto bl = [g.cmd_buf blitCommandEncoder];
                    for (uint32_t sl = 0; sl < n_slices; ++sl) {
                        for (uint32_t lv = 0; lv < n_lvls; ++lv) {
                            uint32_t mw = std::max(1u, dt->width >> lv);
                            uint32_t mh = std::max(1u, dt->height >> lv);
                            uint32_t md = (dt->kind == 2) ? std::max(1u, dt->depth >> lv) : 1u;
                            uint32_t sw = std::max(1u, st->width >> (src_lvl_off + lv));
                            uint32_t sh = std::max(1u, st->height >> (src_lvl_off + lv));
                            uint32_t sd = (st->kind == 2) ? std::max(1u, st->depth >> (src_lvl_off + lv)) : 1u;
                            uint32_t cw = std::min(mw, sw), ch = std::min(mh, sh), cd = std::min(md, sd);
                            if (cw > 0 && ch > 0 && cd > 0) {
                                [bl copyFromTexture:st->mtl_tex sourceSlice:sl sourceLevel:(src_lvl_off + lv)
                                       sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(cw, ch, cd)
                                          toTexture:dt->mtl_tex destinationSlice:sl destinationLevel:lv
                                  destinationOrigin:MTLOriginMake(0, 0, 0)];
                                if (lv < 32u) dt->uploaded_mip_mask.fetch_or(1u << lv, std::memory_order_relaxed);
                            }
                        }
                    }
                    if ((dt->usage & 0x400u) && dt->levels > 1 && !is_compressed_format(dt->d3d_fmt) && !dt->is_depth &&
                        can_mtl_generate_mipmaps(dt->mtl_tex.pixelFormat)) {
                        [bl generateMipmapsForTexture:dt->mtl_tex];
                    }
                    [bl endEncoding];
                }
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        // 32: GetRenderTargetData(this, pRenderTarget, pDestSurface)
        vt[32] = th("Dev::GetRenderTargetData", [](X86Context* c) {
            uint32_t src_va = stack_arg(c, 1), dst_va = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto ss = g.get_surface(src_va), ds = g.get_surface(dst_va);
            if (ss && ds && g.dev && g.textures.count(ss->tex_id) && g.textures.count(ds->tex_id)) {
                auto st = g.textures[ss->tex_id], dt = g.textures[ds->tex_id];
                if (st && dt && st->mtl_tex && !st->is_null_rt && !st->is_depth) {
                    uint32_t w = std::min(ss->width, ds->width);
                    uint32_t h = std::min(ss->height, ds->height);
                    uint32_t dst_pitch = d3d_format_pitch(dt->d3d_fmt, ds->width);
                    uint32_t dst_bpi = dst_pitch * d3d_format_slice_height(dt->d3d_fmt, ds->height);
                    if (w > 0 && h > 0 && dst_bpi > 0) {
                        g.end_render_pass();
                        g.ensure_cmd_buf();
                        id<MTLTexture> read_tex = st->mtl_tex;
                        uint32_t read_slice = ss->slice, read_level = ss->level;
                        if (read_tex.sampleCount > 1 && g.cmd_buf) {
                            MTLTextureDescriptor* rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:read_tex.pixelFormat
                                                                                                           width:ss->width height:ss->height mipmapped:NO];
                            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                            rtd.storageMode = MTLStorageModePrivate;
                            id<MTLTexture> tmp = [g.dev newTextureWithDescriptor:rtd];
                            if (tmp) {
                                g.blit_texture(read_tex, 0, 0, 0, 0, 1, 1, tmp, 0, 0, 0, 0, 1, 1, true, false);
                                read_tex = tmp;
                                read_slice = 0;
                                read_level = 0;
                            }
                        }
                        uint32_t copy_bpp = mtl_format_bytes_per_pixel(read_tex.pixelFormat);
                        uint32_t copy_pitch = w * copy_bpp;
                        uint32_t copy_bpi = copy_pitch * h;
                        id<MTLBuffer> rb = [g.dev newBufferWithLength:copy_bpi options:MTLResourceStorageModeShared];
                        if (rb && g.cmd_buf) {
                            auto bl = [g.cmd_buf blitCommandEncoder];
                            [bl copyFromTexture:read_tex sourceSlice:read_slice sourceLevel:read_level
                                   sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                                       toBuffer:rb destinationOffset:0
                              destinationBytesPerRow:copy_pitch destinationBytesPerImage:copy_bpi];
                            [bl endEncoding];
                            [g.cmd_buf commit];
                            [g.cmd_buf waitUntilCompleted];
                            g.cmd_buf = nil;
                            // GPU finished all work queued in this cmd_buf; recycle retired buffers safely
                            for (auto& kv : g.retired_bufs) {
                                std::lock_guard<std::mutex> plk(kv.first->pool_mtx);
                                if (kv.first->free_mtl_bufs.size() < 16) kv.first->free_mtl_bufs.push_back(kv.second);
                            }
                            g.retired_bufs.clear();
                            g.retired_buf_objs.clear();
                            g.retired_tex_objs.clear();
                            g.retired_overflow_bufs.clear();
                            {
                                std::lock_guard<std::mutex> slk(dt->staging_mtx);
                                uint32_t key = (ds->slice << 8) | ds->level;
                                auto& dst_st = dt->staging[key];
                                if (!dst_st.guest_va) {
                                    dst_st.pitch = dst_pitch;
                                    dst_st.slice_pitch = dst_bpi;
                                    dst_st.size = std::max(16u, dst_bpi);
                                    dst_st.guest_va = GuestMemory::instance().heap_alloc(dst_st.size, true);
                                }
                                if (dst_st.guest_va) {
                                    const uint8_t* sp = static_cast<const uint8_t*>(rb.contents);
                                    uint8_t* dp = g_mem + dst_st.guest_va;
                                    uint32_t row_copy = std::min(copy_pitch, dst_st.pitch);
                                    for (uint32_t y = 0; y < h && (y * dst_st.pitch + row_copy) <= dst_st.size; ++y) {
                                        std::memcpy(dp + y * dst_st.pitch, sp + y * copy_pitch, row_copy);
                                    }
                                    dst_st.from_rt_readback = true;
                                }
                            }
                        }
                    }
                }
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[33] = make_stub("Dev::GetFrontBufferData", 3, S_OK_VAL);

        // 34: StretchRect(this, pSrcSurf, pSrcRect, pDstSurf, pDstRect, Filter)
        vt[34] = th("Dev::StretchRect", [](X86Context* c) {
            uint32_t src_va = stack_arg(c, 1), sr_va = stack_arg(c, 2);
            uint32_t dst_va = stack_arg(c, 3), dr_va = stack_arg(c, 4);
            uint32_t filter = stack_arg(c, 5);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto ss = g.get_surface(src_va), ds = g.get_surface(dst_va);
            if (ss && ds && g.textures.count(ss->tex_id) && g.textures.count(ds->tex_id)) {
                auto st = g.textures[ss->tex_id], dt = g.textures[ds->tex_id];
                if (st->mtl_tex && dt->mtl_tex && !st->is_null_rt && !dt->is_null_rt) {
                    float sx0 = 0, sy0 = 0, sw = 1, sh = 1;
                    float dx0 = 0, dy0 = 0, dw = 1, dh = 1;
                    if (sr_va) {
                        sx0 = static_cast<float>(static_cast<int32_t>(mem_r32(sr_va + 0))) / ss->width;
                        sy0 = static_cast<float>(static_cast<int32_t>(mem_r32(sr_va + 4))) / ss->height;
                        sw  = static_cast<float>(static_cast<int32_t>(mem_r32(sr_va + 8)) - static_cast<int32_t>(mem_r32(sr_va + 0))) / ss->width;
                        sh  = static_cast<float>(static_cast<int32_t>(mem_r32(sr_va + 12)) - static_cast<int32_t>(mem_r32(sr_va + 4))) / ss->height;
                    }
                    if (dr_va) {
                        dx0 = static_cast<float>(static_cast<int32_t>(mem_r32(dr_va + 0))) / ds->width;
                        dy0 = static_cast<float>(static_cast<int32_t>(mem_r32(dr_va + 4))) / ds->height;
                        dw  = static_cast<float>(static_cast<int32_t>(mem_r32(dr_va + 8)) - static_cast<int32_t>(mem_r32(dr_va + 0))) / ds->width;
                        dh  = static_cast<float>(static_cast<int32_t>(mem_r32(dr_va + 12)) - static_cast<int32_t>(mem_r32(dr_va + 4))) / ds->height;
                    }
                    // Hardware 1:1 blit fast path when D3D formats, pixel formats, sample counts, and full dimensions match
                    bool same_surface = (st->mtl_tex == dt->mtl_tex && ss->slice == ds->slice && ss->level == ds->level);
                    if (!sr_va && !dr_va &&
                        st->d3d_fmt == dt->d3d_fmt &&
                        st->mtl_tex.pixelFormat == dt->mtl_tex.pixelFormat &&
                        st->mtl_tex.sampleCount == dt->mtl_tex.sampleCount &&
                        ss->width == ds->width && ss->height == ds->height) {
                        if (!same_surface) {
                            g.end_render_pass();
                            g.ensure_cmd_buf();
                            if (g.cmd_buf) {
                                auto bl = [g.cmd_buf blitCommandEncoder];
                                [bl copyFromTexture:st->mtl_tex sourceSlice:ss->slice sourceLevel:ss->level
                                       sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(ss->width, ss->height, 1)
                                          toTexture:dt->mtl_tex destinationSlice:ds->slice destinationLevel:ds->level
                                  destinationOrigin:MTLOriginMake(0, 0, 0)];
                                if ((dt->usage & 0x400u) && dt->levels > 1 && !is_compressed_format(dt->d3d_fmt) && !dt->is_depth &&
                                    can_mtl_generate_mipmaps(dt->mtl_tex.pixelFormat)) {
                                    [bl generateMipmapsForTexture:dt->mtl_tex];
                                }
                                [bl endEncoding];
                            }
                        }
                    } else {
                        id<MTLTexture> src_t = g.get_sample_texture(st, false);
                        g.blit_texture(src_t, ss->slice, ss->level, sx0, sy0, sw, sh,
                                       dt->mtl_tex, ds->slice, ds->level, dx0, dy0, dw, dh, filter != 1);
                        if ((dt->usage & 0x400u) && dt->levels > 1 && !is_compressed_format(dt->d3d_fmt) && !dt->is_depth &&
                            can_mtl_generate_mipmaps(dt->mtl_tex.pixelFormat) && g.cmd_buf) {
                            auto bl = [g.cmd_buf blitCommandEncoder];
                            [bl generateMipmapsForTexture:dt->mtl_tex];
                            [bl endEncoding];
                        }
                    }
                    if (g.inspect_active && g.inspect_fp) {
                        std::fprintf(g.inspect_fp,
                                     "[STRETCH] src=t%u(%ux%u %s ms=%u) -> dst=t%u(%ux%u %s ms=%u) filter=%s\n",
                                     st->obj_id, ss->width, ss->height, d3d_fmt_name(st->d3d_fmt), st->sample_count,
                                     dt->obj_id, ds->width, ds->height, d3d_fmt_name(dt->d3d_fmt), dt->sample_count,
                                     d3d_filt_name(filter));
                    }
                }
            }
            ret_stdcall(c, 6, S_OK_VAL);
        });
        // 35: ColorFill(this, pSurface, pRect, color)
        vt[35] = th("Dev::ColorFill", [](X86Context* c) {
            uint32_t surf_va = stack_arg(c, 1), rect_va = stack_arg(c, 2), col = stack_arg(c, 3);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto ds = g.get_surface(surf_va);
            if (ds && g.dev && g.textures.count(ds->tex_id)) {
                auto dt = g.textures[ds->tex_id];
                if (dt && dt->mtl_tex && !dt->is_null_rt && !dt->is_depth &&
                    (dt->mtl_tex.usage & MTLTextureUsageRenderTarget)) {
                    g.end_render_pass();
                    g.ensure_cmd_buf();
                    if (g.cmd_buf) {
                        MTLClearColor cc = MTLClearColorMake(
                            ((col >> 16) & 0xFFu) / 255.0,
                            ((col >>  8) & 0xFFu) / 255.0,
                            ((col >>  0) & 0xFFu) / 255.0,
                            ((col >> 24) & 0xFFu) / 255.0);
                        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                        rpd.colorAttachments[0].texture = dt->mtl_tex;
                        rpd.colorAttachments[0].level = ds->level;
                        rpd.colorAttachments[0].slice = ds->slice;
                        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                        if (!rect_va) {
                            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                            rpd.colorAttachments[0].clearColor = cc;
                            id<MTLRenderCommandEncoder> renc = [g.cmd_buf renderCommandEncoderWithDescriptor:rpd];
                            [renc endEncoding];
                        } else {
                            rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
                            id<MTLRenderCommandEncoder> renc = [g.cmd_buf renderCommandEncoderWithDescriptor:rpd];
                            int32_t rx0 = std::clamp<int32_t>(static_cast<int32_t>(mem_r32(rect_va + 0)), 0, static_cast<int32_t>(ds->width));
                            int32_t ry0 = std::clamp<int32_t>(static_cast<int32_t>(mem_r32(rect_va + 4)), 0, static_cast<int32_t>(ds->height));
                            int32_t rx1 = std::clamp<int32_t>(static_cast<int32_t>(mem_r32(rect_va + 8)), rx0, static_cast<int32_t>(ds->width));
                            int32_t ry1 = std::clamp<int32_t>(static_cast<int32_t>(mem_r32(rect_va + 12)), ry0, static_cast<int32_t>(ds->height));
                            if (rx1 > rx0 && ry1 > ry0) {
                                uint32_t cf_key = static_cast<uint32_t>(dt->mtl_tex.pixelFormat) |
                                                  (static_cast<uint32_t>(dt->mtl_tex.sampleCount) << 16);
                                id<MTLRenderPipelineState> pso = nil;
                                auto cfit = g.colorfill_psos.find(cf_key);
                                if (cfit != g.colorfill_psos.end()) {
                                    pso = cfit->second;
                                } else {
                                    MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
                                    pd.rasterSampleCount = dt->mtl_tex.sampleCount;
                                    pd.vertexFunction = g.clear_vs;
                                    pd.fragmentFunction = g.clear_ps;
                                    pd.colorAttachments[0].pixelFormat = dt->mtl_tex.pixelFormat;
                                    pso = g.create_pso_with_archive(pd, "colorfill");
                                    if (pso) g.colorfill_psos[cf_key] = pso;
                                }
                                if (pso) {
                                    [renc setRenderPipelineState:pso];
                                    [renc setViewport:{0.0, 0.0, static_cast<double>(ds->width), static_cast<double>(ds->height), 0.0, 1.0}];
                                    struct ClearParams { float rect[4]; float color[4]; float depth; float pad[3]; };
                                    ClearParams cp{
                                        { static_cast<float>(rx0) / ds->width, static_cast<float>(ry0) / ds->height,
                                          static_cast<float>(rx1 - rx0) / ds->width, static_cast<float>(ry1 - ry0) / ds->height },
                                        { static_cast<float>(cc.red), static_cast<float>(cc.green),
                                          static_cast<float>(cc.blue), static_cast<float>(cc.alpha) },
                                        1.0f, {0, 0, 0}
                                    };
                                    [renc setVertexBytes:&cp length:sizeof(cp) atIndex:0];
                                    [renc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                                }
                            }
                            [renc endEncoding];
                        }
                    }
                }
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[36] = th("Dev::CreateOffscreenPlainSurface", [make_standalone_surf](X86Context* c) {
            make_standalone_surf(stack_arg(c, 1), stack_arg(c, 2), stack_arg(c, 3), 0, false, false, true, stack_arg(c, 5));
            ret_stdcall(c, 7, S_OK_VAL);
        });

        // 37..40: RenderTarget & DepthStencil binding
        vt[37] = th("Dev::SetRenderTarget", [](X86Context* c) {
            uint32_t idx = stack_arg(c, 1), rt = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (idx < 4) {
                if (g.cur_rt_va[idx] != rt) {
                    if (idx == 0 && g.inspect_active) g.inspect_snapshot_rt0("rt");
                    // Trigger D3DUSAGE_AUTOGENMIPMAP when switching away from an autogen RT
                    auto prev_s = g.get_surface(g.cur_rt_va[idx]);
                    std::shared_ptr<TextureObj> autogen_t;
                    if (prev_s && g.textures.count(prev_s->tex_id)) {
                        auto pt = g.textures[prev_s->tex_id];
                        if (pt && pt->mtl_tex && (pt->usage & 0x400u) && pt->levels > 1 &&
                            !is_compressed_format(pt->d3d_fmt) && !pt->is_depth &&
                            can_mtl_generate_mipmaps(pt->mtl_tex.pixelFormat)) {
                            autogen_t = pt;
                        }
                    }
                    g.end_render_pass();
                    if (autogen_t) {
                        g.ensure_cmd_buf();
                        if (g.cmd_buf) {
                            auto bl = [g.cmd_buf blitCommandEncoder];
                            [bl generateMipmapsForTexture:autogen_t->mtl_tex];
                            [bl endEncoding];
                        }
                    }
                    g.cur_rt_va[idx] = rt;
                    g.pso_dirty = true;
                }
                // D3D9 spec: SetRenderTarget(0, rt) ALWAYS resets viewport to full RT0 size even if rt is unchanged!
                if (idx == 0) {
                    auto s = g.get_surface(rt);
                    if (s) {
                        g.vp = {0, 0, s->width, s->height, 0.0f, 1.0f};
                        if (g.pass_active && g.enc) {
                            [g.enc setViewport:{0.0, 0.0, static_cast<double>(s->width), static_cast<double>(s->height), 0.0, 1.0}];
                        }
                    }
                }
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[38] = th("Dev::GetRenderTarget", [](X86Context* c) {
            uint32_t idx = stack_arg(c, 1), pp = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp && idx < 4) {
                mem_w32(pp, g.cur_rt_va[idx]);
                if (auto s = g.get_surface(g.cur_rt_va[idx])) {
                    s->ref_count++;
                    auto tit = g.textures.find(s->tex_id);
                    if (tit != g.textures.end() && tit->second->kind != 3) tit->second->ref_count++;
                }
            }
            ret_stdcall(c, 3, (idx < 4 && g.cur_rt_va[idx]) ? S_OK_VAL : D3DERR_NOTFOUND);
        });
        vt[39] = th("Dev::SetDepthStencilSurface", [](X86Context* c) {
            uint32_t ds = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.cur_ds_va != ds) {
                if (g.inspect_active) g.inspect_snapshot_rt0("ds");
                g.end_render_pass();
                g.cur_ds_va = ds;
                g.cur_ds_is_d16 = false;
                if (auto ds_s = g.get_surface(ds)) {
                    auto dit = g.textures.find(ds_s->tex_id);
                    if (dit != g.textures.end() && dit->second->mtl_tex &&
                        dit->second->mtl_tex.pixelFormat == MTLPixelFormatDepth16Unorm) {
                        g.cur_ds_is_d16 = true;
                    }
                }
                g.pso_dirty = true;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[40] = th("Dev::GetDepthStencilSurface", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp) {
                mem_w32(pp, g.cur_ds_va);
                if (auto s = g.get_surface(g.cur_ds_va)) {
                    s->ref_count++;
                    auto tit = g.textures.find(s->tex_id);
                    if (tit != g.textures.end() && tit->second->kind != 3) tit->second->ref_count++;
                }
            }
            ret_stdcall(c, 2, g.cur_ds_va ? S_OK_VAL : D3DERR_NOTFOUND);
        });

        vt[41] = make_stub("Dev::BeginScene", 1, S_OK_VAL);
        vt[42] = make_stub("Dev::EndScene", 1, S_OK_VAL);

        // 43: Clear(this, Count, pRects, Flags, Color, Z, Stencil)
        vt[43] = th("Dev::Clear", [](X86Context* c) {
            uint32_t count = stack_arg(c, 1);
            uint32_t prects = stack_arg(c, 2);
            uint32_t flags = stack_arg(c, 3);
            uint32_t color = stack_arg(c, 4);
            uint32_t zbits = stack_arg(c, 5);
            uint32_t stencil = stack_arg(c, 6);
            float zval = 1.0f; std::memcpy(&zval, &zbits, 4);

            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (!g.dev || flags == 0) { ret_stdcall(c, 7, S_OK_VAL); return; }

            // Determine active render target dimensions (from RT0 or DS)
            uint32_t rt_w = g.bb_width, rt_h = g.bb_height;
            bool found_att = false;
            for (int i = 0; i < 4; ++i) {
                auto s = g.get_surface(g.cur_rt_va[i]);
                if (s && g.textures.count(s->tex_id) && g.textures[s->tex_id]->mtl_tex && !g.textures[s->tex_id]->is_null_rt) {
                    rt_w = s->width; rt_h = s->height; found_att = true; break;
                }
            }
            if (!found_att) {
                auto ds = g.get_surface(g.cur_ds_va);
                if (ds && g.textures.count(ds->tex_id) && g.textures[ds->tex_id]->mtl_tex) {
                    rt_w = ds->width; rt_h = ds->height;
                }
            }

            // Compute D3D9 effective clip rect = Viewport ∩ Scissor (if enabled) ∩ [0..rt_w, 0..rt_h]
            int32_t cx0 = static_cast<int32_t>(std::min<uint32_t>(g.vp.x, rt_w));
            int32_t cy0 = static_cast<int32_t>(std::min<uint32_t>(g.vp.y, rt_h));
            int32_t cx1 = static_cast<int32_t>(std::min<uint32_t>(g.vp.x + (g.vp.w ? g.vp.w : rt_w), rt_w));
            int32_t cy1 = static_cast<int32_t>(std::min<uint32_t>(g.vp.y + (g.vp.h ? g.vp.h : rt_h), rt_h));
            if (g.rs[174]) {
                cx0 = std::max(cx0, g.scissor.l);
                cy0 = std::max(cy0, g.scissor.t);
                cx1 = std::min(cx1, g.scissor.r);
                cy1 = std::min(cy1, g.scissor.b);
            }
            if (cx1 <= cx0 || cy1 <= cy0) { ret_stdcall(c, 7, S_OK_VAL); return; }

            bool full_target = (count == 0 && cx0 == 0 && cy0 == 0 &&
                                cx1 == static_cast<int32_t>(rt_w) && cy1 == static_cast<int32_t>(rt_h));
            if (g.inspect_active && g.inspect_fp) {
                std::fprintf(g.inspect_fp,
                             "[CLEAR] flags=0x%X color=0x%08X z=%.4f st=%u full=%d rt=%ux%u vp=(%u,%u,%u,%u)\n",
                             flags, color, zval, stencil, full_target ? 1 : 0, rt_w, rt_h,
                             g.vp.x, g.vp.y, g.vp.w, g.vp.h);
            }
            if (full_target) {
                // Fast hardware MTLLoadActionClear when clearing the entire target
                g.end_render_pass();
                if (flags & 1u) {
                    g.pending_clear_color = true;
                    g.clear_color = MTLClearColorMake(
                        ((color >> 16) & 0xFF) / 255.0,
                        ((color >>  8) & 0xFF) / 255.0,
                        ((color >>  0) & 0xFF) / 255.0,
                        ((color >> 24) & 0xFF) / 255.0);
                }
                if (flags & 2u) { g.pending_clear_depth = true; g.clear_depth = zval; }
                if (flags & 4u) { g.pending_clear_stencil = true; g.clear_stencil = stencil; }
                g.begin_render_pass_if_needed();
            } else {
                // Partial viewport / scissor / pRects clear (CRITICAL for Burnout's 3-cascade tiled shadow map!)
                // Draw a clear quad inside the open render pass (MTLLoadActionLoad) so other regions stay intact.
                if (g.begin_render_pass_if_needed()) {
                    bool clear_col = (flags & 1u) != 0;
                    bool clear_z   = (flags & 2u) != 0;
                    bool clear_s   = (flags & 4u) != 0;
                    id<MTLRenderPipelineState> cpso = g.get_clear_pso(clear_col);
                    id<MTLDepthStencilState> cds = g.get_clear_depth_state(clear_z, clear_s);
                    if (cpso && cds) {
                        [g.enc setRenderPipelineState:cpso];
                        [g.enc setDepthStencilState:cds];
                        [g.enc setCullMode:MTLCullModeNone];
                        [g.enc setTriangleFillMode:MTLTriangleFillModeFill];
                        [g.enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
                        if (clear_s) [g.enc setStencilReferenceValue:(stencil & 0xFFu)];
                        MTLViewport full_vp{0.0, 0.0, static_cast<double>(g.active_rt_w), static_cast<double>(g.active_rt_h), 0.0, 1.0};
                        [g.enc setViewport:full_vp];
                        [g.enc setScissorRect:MTLScissorRect{0, 0, g.active_rt_w, g.active_rt_h}];

                        struct ClearParams { float rect[4]; float color[4]; float depth; uint32_t p0, p1, p2; };
                        ClearParams cp{};
                        cp.color[0] = ((color >> 16) & 0xFF) / 255.0f;
                        cp.color[1] = ((color >>  8) & 0xFF) / 255.0f;
                        cp.color[2] = ((color >>  0) & 0xFF) / 255.0f;
                        cp.color[3] = ((color >> 24) & 0xFF) / 255.0f;
                        if (g.rs[194]) {
                            auto s0 = g.get_surface(g.cur_rt_va[0]);
                            if (s0 && g.textures.count(s0->tex_id) && g.textures[s0->tex_id]->mtl_tex &&
                                srgb_view_format_for(g.textures[s0->tex_id]->mtl_tex.pixelFormat) != MTLPixelFormatInvalid) {
                                cp.color[0] = static_cast<float>(srgb_to_linear_channel(cp.color[0]));
                                cp.color[1] = static_cast<float>(srgb_to_linear_channel(cp.color[1]));
                                cp.color[2] = static_cast<float>(srgb_to_linear_channel(cp.color[2]));
                            }
                        }
                        cp.depth = zval;

                        auto draw_clear_rect = [&](int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
                            x0 = std::max(x0, cx0); y0 = std::max(y0, cy0);
                            x1 = std::min(x1, cx1); y1 = std::min(y1, cy1);
                            if (x1 <= x0 || y1 <= y0) return;
                            cp.rect[0] = static_cast<float>(x0) / static_cast<float>(g.active_rt_w);
                            cp.rect[1] = static_cast<float>(y0) / static_cast<float>(g.active_rt_h);
                            cp.rect[2] = static_cast<float>(x1 - x0) / static_cast<float>(g.active_rt_w);
                            cp.rect[3] = static_cast<float>(y1 - y0) / static_cast<float>(g.active_rt_h);
                            [g.enc setVertexBytes:&cp length:sizeof(cp) atIndex:0];
                            [g.enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                        };

                        if (count > 0 && prects) {
                            for (uint32_t i = 0; i < count; ++i) {
                                int32_t rx0 = static_cast<int32_t>(mem_r32(prects + i * 16u + 0));
                                int32_t ry0 = static_cast<int32_t>(mem_r32(prects + i * 16u + 4));
                                int32_t rx1 = static_cast<int32_t>(mem_r32(prects + i * 16u + 8));
                                int32_t ry1 = static_cast<int32_t>(mem_r32(prects + i * 16u + 12));
                                draw_clear_rect(rx0, ry0, rx1, ry1);
                            }
                        } else {
                            draw_clear_rect(cx0, cy0, cx1, cy1);
                        }

                        // Restore active viewport & scissor for subsequent draws (and invalidate encoder state modified by clear quad)
                        g.reset_encoder_state();
                        double ox = std::min<double>(g.vp.x, g.active_rt_w);
                        double oy = std::min<double>(g.vp.y, g.active_rt_h);
                        double ow = std::max<double>(1.0, std::min<double>(g.vp.w ? g.vp.w : g.active_rt_w, g.active_rt_w - ox));
                        double oh = std::max<double>(1.0, std::min<double>(g.vp.h ? g.vp.h : g.active_rt_h, g.active_rt_h - oy));
                        [g.enc setViewport:MTLViewport{ox, oy, ow, oh, g.vp.minz, g.vp.maxz}];
                        if (g.rs[174]) {
                            uint32_t sx = static_cast<uint32_t>(std::clamp<int32_t>(g.scissor.l, 0, static_cast<int32_t>(g.active_rt_w)));
                            uint32_t sy = static_cast<uint32_t>(std::clamp<int32_t>(g.scissor.t, 0, static_cast<int32_t>(g.active_rt_h)));
                            uint32_t sr = static_cast<uint32_t>(std::clamp<int32_t>(g.scissor.r, static_cast<int32_t>(sx), static_cast<int32_t>(g.active_rt_w)));
                            uint32_t sb = static_cast<uint32_t>(std::clamp<int32_t>(g.scissor.b, static_cast<int32_t>(sy), static_cast<int32_t>(g.active_rt_h)));
                            if (sr > sx && sb > sy) [g.enc setScissorRect:MTLScissorRect{sx, sy, sr - sx, sb - sy}];
                        }
                    }
                }
            }
            ret_stdcall(c, 7, S_OK_VAL);
        });

        vt[44] = make_stub("Dev::SetTransform", 3, S_OK_VAL);
        vt[45] = make_stub("Dev::GetTransform", 3, S_OK_VAL);
        vt[46] = make_stub("Dev::MultiplyTransform", 3, S_OK_VAL);

        vt[47] = th("Dev::SetViewport", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (p) {
                g.vp.x = mem_r32(p + 0); g.vp.y = mem_r32(p + 4);
                g.vp.w = mem_r32(p + 8); g.vp.h = mem_r32(p + 12);
                uint32_t mn = mem_r32(p + 16), mx = mem_r32(p + 20);
                std::memcpy(&g.vp.minz, &mn, 4); std::memcpy(&g.vp.maxz, &mx, 4);
                if (g.pass_active && g.enc) {
                    double ox = std::min<double>(g.vp.x, g.active_rt_w);
                    double oy = std::min<double>(g.vp.y, g.active_rt_h);
                    double ow = std::max<double>(1.0, std::min<double>(g.vp.w ? g.vp.w : g.active_rt_w, g.active_rt_w - ox));
                    double oh = std::max<double>(1.0, std::min<double>(g.vp.h ? g.vp.h : g.active_rt_h, g.active_rt_h - oy));
                    g.active_vp_w = static_cast<float>(ow);
                    g.active_vp_h = static_cast<float>(oh);
                    MTLViewport mvp{ox, oy, ow, oh, g.vp.minz, g.vp.maxz};
                    [g.enc setViewport:mvp];
                }
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[48] = th("Dev::GetViewport", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (p) {
                mem_w32(p + 0, g.vp.x); mem_w32(p + 4, g.vp.y);
                mem_w32(p + 8, g.vp.w); mem_w32(p + 12, g.vp.h);
                uint32_t mn, mx; std::memcpy(&mn, &g.vp.minz, 4); std::memcpy(&mx, &g.vp.maxz, 4);
                mem_w32(p + 16, mn); mem_w32(p + 20, mx);
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        for (int i = 49; i <= 56; ++i) vt[i] = make_stub("Dev::FF_" + std::to_string(i), (i == 49 || i == 50) ? 2u : 3u, S_OK_VAL);

        vt[57] = th("Dev::SetRenderState", [](X86Context* c) {
            uint32_t st = stack_arg(c, 1), val = stack_arg(c, 2);
            auto& g = g_d3d();
            if (st < 256 && g.rs[st] != val) {
                if (st == 194 && ((val != 0) != (g.rs[194] != 0))) {
                    // Switching D3DRS_SRGBWRITEENABLE switches the color attachment pixel format view
                    std::lock_guard<std::mutex> lk(g.mtx);
                    g.end_render_pass();
                    g.pso_dirty = true;
                }
                g.rs[st] = val;
                switch (st) {
                    case 19: case 20: case 27: case 168: case 171:
                    case 190: case 191: case 192: case 206: case 207: case 208: case 209:
                        g.pso_dirty = true;
                        break;
                    case 7: case 14: case 23: case 52: case 53: case 54: case 55: case 56:
                    case 58: case 59: case 185: case 186: case 187: case 188: case 189:
                        g.ds_dirty = true;
                        break;
                    case 15: case 24: case 25:
                        g.ps_state_dirty = true;
                        break;
                    default: break;
                }
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[58] = th("Dev::GetRenderState", [](X86Context* c) {
            uint32_t st = stack_arg(c, 1), pv = stack_arg(c, 2);
            if (pv && st < 256) mem_w32(pv, g_d3d().rs[st]);
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[59] = make_stub("Dev::CreateStateBlock", 3, E_FAIL_VAL);
        vt[60] = make_stub("Dev::BeginStateBlock", 1, S_OK_VAL);
        vt[61] = make_stub("Dev::EndStateBlock", 2, S_OK_VAL);
        vt[62] = make_stub("Dev::SetClipStatus", 2, S_OK_VAL);
        vt[63] = make_stub("Dev::GetClipStatus", 2, S_OK_VAL);
        vt[64] = th("Dev::GetTexture", [](X86Context* c) {
            uint32_t st = stack_arg(c, 1), pp = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp && st < 16) {
                mem_w32(pp, g.cur_tex_va[st]);
                if (g.cur_tex_obj[st]) g.cur_tex_obj[st]->ref_count++;
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[65] = th("Dev::SetTexture", [](X86Context* c) {
            uint32_t st = stack_arg(c, 1), tex = stack_arg(c, 2);
            auto& g = g_d3d();
            if (st < 16 && g.cur_tex_va[st] != tex) {
                std::lock_guard<std::mutex> lk(g.mtx);
                g.cur_tex_va[st] = tex;
                g.cur_tex_obj[st] = g.get_texture(tex);
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[66] = make_stub("Dev::GetTextureStageState", 4, S_OK_VAL);
        vt[67] = make_stub("Dev::SetTextureStageState", 4, S_OK_VAL);
        vt[68] = th("Dev::GetSamplerState", [](X86Context* c) {
            uint32_t s = stack_arg(c, 1), t = stack_arg(c, 2), pv = stack_arg(c, 3);
            if (pv && s < 16 && t < 16) mem_w32(pv, g_d3d().ss[s][t]);
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[69] = th("Dev::SetSamplerState", [](X86Context* c) {
            uint32_t s = stack_arg(c, 1), t = stack_arg(c, 2), v = stack_arg(c, 3);
            auto& g = g_d3d();
            if (s < 16 && t < 16 && g.ss[s][t] != v) {
                g.ss[s][t] = v;
                if (t == 8) g.ps_state_dirty = true;
                else g.smp_dirty_mask |= static_cast<uint16_t>(1u << s);
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[70] = th("Dev::ValidateDevice", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1); if (p) mem_w32(p, 1);
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[71] = make_stub("Dev::SetPaletteEntries", 3, S_OK_VAL);
        vt[72] = make_stub("Dev::GetPaletteEntries", 3, S_OK_VAL);
        vt[73] = make_stub("Dev::SetCurrentTexturePalette", 2, S_OK_VAL);
        vt[74] = make_stub("Dev::GetCurrentTexturePalette", 2, S_OK_VAL);
        vt[75] = th("Dev::SetScissorRect", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (p) {
                g.scissor.l = static_cast<int32_t>(mem_r32(p + 0));
                g.scissor.t = static_cast<int32_t>(mem_r32(p + 4));
                g.scissor.r = static_cast<int32_t>(mem_r32(p + 8));
                g.scissor.b = static_cast<int32_t>(mem_r32(p + 12));
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[76] = th("Dev::GetScissorRect", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (p) {
                mem_w32(p + 0, static_cast<uint32_t>(g.scissor.l));
                mem_w32(p + 4, static_cast<uint32_t>(g.scissor.t));
                mem_w32(p + 8, static_cast<uint32_t>(g.scissor.r));
                mem_w32(p + 12, static_cast<uint32_t>(g.scissor.b));
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[77] = make_stub("Dev::SetSoftwareVertexProcessing", 2, S_OK_VAL);
        vt[78] = make_stub("Dev::GetSoftwareVertexProcessing", 1, 0);
        vt[79] = make_stub("Dev::SetNPatchMode", 2, S_OK_VAL);
        vt[80] = make_stub("Dev::GetNPatchMode", 1, 0);

        // 81: DrawPrimitive(this, PrimType, StartVertex, PrimCount)
        vt[81] = th("Dev::DrawPrimitive", [](X86Context* c) {
            uint32_t pt = stack_arg(c, 1), start_v = stack_arg(c, 2), pcnt = stack_arg(c, 3);
            if (pcnt > 0) {
                auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
                uint32_t inst = 1;
                if (g.prepare_draw(0, inst, pt, false)) {
                    if (g.inspect_active) g.inspect_log_draw("DP", pt, pcnt, inst);
                    if (pt == 6) { // TRIANGLEFAN -> expand to indexed triangles (reusable scratch buffer)
                        g.scratch_fan_idx.resize(pcnt * 3u);
                        for (uint32_t i = 0; i < pcnt; ++i) {
                            g.scratch_fan_idx[i * 3 + 0] = start_v;
                            g.scratch_fan_idx[i * 3 + 1] = start_v + i + 1;
                            g.scratch_fan_idx[i * 3 + 2] = start_v + i + 2;
                        }
                        __unsafe_unretained id<MTLBuffer> ibuf = nil;
                        uint32_t ioff = g.ring_alloc(g.scratch_fan_idx.data(), static_cast<uint32_t>(g.scratch_fan_idx.size() * 4u), ibuf);
                        [g.enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:pcnt * 3u
                                           indexType:MTLIndexTypeUInt32 indexBuffer:ibuf indexBufferOffset:ioff
                                       instanceCount:inst];
                    } else {
                        MTLPrimitiveType mpt; uint32_t vcnt = 0;
                        if (MetalD3D9::d3d_prim_to_mtl(pt, pcnt, mpt, vcnt)) {
                            [g.enc drawPrimitives:mpt vertexStart:start_v vertexCount:vcnt instanceCount:inst];
                        }
                    }
                }
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });

        // 82: DrawIndexedPrimitive(this, PrimType, BaseVertexIndex, MinVert, NumVerts, StartIndex, PrimCount)
        vt[82] = th("Dev::DrawIndexedPrimitive", [](X86Context* c) {
            uint32_t pt = stack_arg(c, 1);
            int32_t base_v = static_cast<int32_t>(stack_arg(c, 2));
            uint32_t start_i = stack_arg(c, 5), pcnt = stack_arg(c, 6);
            if (pcnt > 0) {
                auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
                const auto& ib = g.cur_ib_obj;
                uint32_t inst = 1;
                if (ib && ib->mtl_buf && g.prepare_draw(0, inst, pt, true)) {
                    if (g.inspect_active) g.inspect_log_draw("DIP", pt, pcnt, inst);
                    ib->dynamic_bound = true;
                    bool is32 = (ib->fvf_or_fmt == D3DFMT_INDEX32);
                    MTLIndexType itype = is32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16;
                    uint32_t isz = is32 ? 4u : 2u;
                    if (pt == 6) { // D3DPT_TRIANGLEFAN -> expand indexed fan to triangle list
                        g.scratch_fan_idx.resize(pcnt * 3u);
                        const uint8_t* ib_base = static_cast<const uint8_t*>(ib->mtl_buf.contents) + start_i * isz;
                        auto rd_idx = [&](uint32_t k) -> uint32_t {
                            if (is32) { uint32_t v; std::memcpy(&v, ib_base + k * 4u, 4); return v; }
                            uint16_t v; std::memcpy(&v, ib_base + k * 2u, 2); return v;
                        };
                        uint32_t i0 = rd_idx(0);
                        for (uint32_t k = 0; k < pcnt; ++k) {
                            g.scratch_fan_idx[k * 3 + 0] = i0;
                            g.scratch_fan_idx[k * 3 + 1] = rd_idx(k + 1);
                            g.scratch_fan_idx[k * 3 + 2] = rd_idx(k + 2);
                        }
                        __unsafe_unretained id<MTLBuffer> tbuf = nil;
                        uint32_t toff = g.ring_alloc(g.scratch_fan_idx.data(), static_cast<uint32_t>(g.scratch_fan_idx.size() * 4u), tbuf);
                        [g.enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:pcnt * 3u
                                           indexType:MTLIndexTypeUInt32 indexBuffer:tbuf indexBufferOffset:toff
                                       instanceCount:inst baseVertex:base_v baseInstance:0];
                    } else {
                        MTLPrimitiveType mpt; uint32_t icnt = 0;
                        if (MetalD3D9::d3d_prim_to_mtl(pt, pcnt, mpt, icnt)) {
                            [g.enc drawIndexedPrimitives:mpt indexCount:icnt indexType:itype
                                             indexBuffer:ib->mtl_buf indexBufferOffset:start_i * isz
                                           instanceCount:inst baseVertex:base_v baseInstance:0];
                        }
                    }
                }
            }
            ret_stdcall(c, 7, S_OK_VAL);
        });

        // 83: DrawPrimitiveUP(this, PrimType, PrimCount, pVertData, Stride)
        vt[83] = th("Dev::DrawPrimitiveUP", [](X86Context* c) {
            uint32_t pt = stack_arg(c, 1), pcnt = stack_arg(c, 2);
            uint32_t vdata = stack_arg(c, 3), stride = stack_arg(c, 4);
            if (pcnt > 0 && vdata && stride > 0) {
                auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
                uint32_t inst = 1;
                if (g.prepare_draw(stride, inst, pt, false)) {
                    if (g.inspect_active) g.inspect_log_draw("DPUP", pt, pcnt, inst);
                    uint32_t vcnt = (pt == 6) ? (pcnt + 2u) : 0u;
                    MTLPrimitiveType mpt = MTLPrimitiveTypeTriangle;
                    if (pt == 6 || MetalD3D9::d3d_prim_to_mtl(pt, pcnt, mpt, vcnt)) {
                        __unsafe_unretained id<MTLBuffer> vbuf = nil;
                        uint32_t voff = g.ring_alloc(g_mem + vdata, vcnt * stride, vbuf);
                        [g.enc setVertexBuffer:vbuf offset:voff atIndex:8];
                        g.enc_vb[0] = nil;
                        if (pt == 6) {
                            g.scratch_fan_idx.resize(pcnt * 3u);
                            for (uint32_t i = 0; i < pcnt; ++i) {
                                g.scratch_fan_idx[i * 3 + 0] = 0;
                                g.scratch_fan_idx[i * 3 + 1] = i + 1;
                                g.scratch_fan_idx[i * 3 + 2] = i + 2;
                            }
                            __unsafe_unretained id<MTLBuffer> ibuf = nil;
                            uint32_t ioff = g.ring_alloc(g.scratch_fan_idx.data(), static_cast<uint32_t>(g.scratch_fan_idx.size() * 4u), ibuf);
                            [g.enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:pcnt * 3u
                                               indexType:MTLIndexTypeUInt32 indexBuffer:ibuf indexBufferOffset:ioff];
                        } else {
                            [g.enc drawPrimitives:mpt vertexStart:0 vertexCount:vcnt];
                        }
                    }
                }
            }
            ret_stdcall(c, 5, S_OK_VAL);
        });

        // 84: DrawIndexedPrimitiveUP(this, PrimType, MinVert, NumVerts, PrimCount, pIdx, IdxFmt, pVert, Stride)
        vt[84] = th("Dev::DrawIndexedPrimitiveUP", [](X86Context* c) {
            uint32_t pt = stack_arg(c, 1), min_v = stack_arg(c, 2), num_v = stack_arg(c, 3), pcnt = stack_arg(c, 4);
            uint32_t idata = stack_arg(c, 5), ifmt = stack_arg(c, 6);
            uint32_t vdata = stack_arg(c, 7), stride = stack_arg(c, 8);
            if (pcnt > 0 && vdata && idata && stride > 0) {
                auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
                uint32_t inst = 1;
                bool is32 = (ifmt == D3DFMT_INDEX32);
                uint32_t total_verts = std::max(1u, min_v + num_v);
                if (pt == 6 && g.prepare_draw(stride, inst, pt, false)) {
                    if (g.inspect_active) g.inspect_log_draw("DIPUP", pt, pcnt, inst);
                    __unsafe_unretained id<MTLBuffer> vbuf = nil, ibuf = nil;
                    uint32_t voff = g.ring_alloc(g_mem + vdata, total_verts * stride, vbuf);
                    g.scratch_fan_idx.resize(pcnt * 3u);
                    auto rd_idx = [&](uint32_t pos) -> uint32_t {
                        return is32 ? mem_r32(idata + pos * 4u) : static_cast<uint32_t>(mem_r16(idata + pos * 2u));
                    };
                    uint32_t v0 = rd_idx(0);
                    for (uint32_t i = 0; i < pcnt; ++i) {
                        g.scratch_fan_idx[i * 3 + 0] = v0;
                        g.scratch_fan_idx[i * 3 + 1] = rd_idx(i + 1);
                        g.scratch_fan_idx[i * 3 + 2] = rd_idx(i + 2);
                    }
                    uint32_t ioff = g.ring_alloc(g.scratch_fan_idx.data(), static_cast<uint32_t>(g.scratch_fan_idx.size() * 4u), ibuf);
                    [g.enc setVertexBuffer:vbuf offset:voff atIndex:8];
                    g.enc_vb[0] = nil;
                    [g.enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:pcnt * 3u
                                       indexType:MTLIndexTypeUInt32 indexBuffer:ibuf indexBufferOffset:ioff];
                } else {
                    MTLPrimitiveType mpt; uint32_t icnt = 0;
                    if (MetalD3D9::d3d_prim_to_mtl(pt, pcnt, mpt, icnt) && g.prepare_draw(stride, inst, pt, false)) {
                        if (g.inspect_active) g.inspect_log_draw("DIPUP", pt, pcnt, inst);
                        __unsafe_unretained id<MTLBuffer> vbuf = nil, ibuf = nil;
                        uint32_t voff = g.ring_alloc(g_mem + vdata, total_verts * stride, vbuf);
                        uint32_t ioff = g.ring_alloc(g_mem + idata, icnt * (is32 ? 4u : 2u), ibuf);
                        [g.enc setVertexBuffer:vbuf offset:voff atIndex:8];
                        g.enc_vb[0] = nil;
                        [g.enc drawIndexedPrimitives:mpt indexCount:icnt
                                           indexType:(is32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16)
                                         indexBuffer:ibuf indexBufferOffset:ioff];
                    }
                }
            }
            ret_stdcall(c, 9, S_OK_VAL);
        });
        vt[85] = make_stub("Dev::ProcessVertices", 7, S_OK_VAL);

        // 86: CreateVertexDeclaration(this, pVertexElements, ppDecl)
        vt[86] = th("Dev::CreateVertexDeclaration", [](X86Context* c) {
            uint32_t pe = stack_arg(c, 1), pp = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto vd = std::make_shared<VertexDeclObj>();
            vd->id = g.next_id++;
            if (pe) {
                for (int i = 0; i < 64; ++i) {
                    D3DVertexElement el{};
                    std::memcpy(&el, g_mem + pe + i * 8u, 8);
                    if (el.stream == 0xFF || el.type == 17) break; // D3DDECL_END()
                    vd->elems.push_back(el);
                }
            }
            g.vdecls[vd->id] = vd;
            if (pp) mem_w32(pp, alloc_com_obj(g.vt_vdecl, vd->id));
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[87] = th("Dev::SetVertexDeclaration", [](X86Context* c) {
            uint32_t v = stack_arg(c, 1);
            auto& g = g_d3d();
            if (g.cur_vdecl_va != v) {
                std::lock_guard<std::mutex> lk(g.mtx);
                g.cur_vdecl_va = v;
                auto it = v ? g.vdecls.find(get_com_id(v)) : g.vdecls.end();
                g.cur_vdecl_obj = (it != g.vdecls.end()) ? it->second : nullptr;
                g.pso_dirty = true;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[88] = th("Dev::GetVertexDeclaration", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp) {
                mem_w32(pp, g.cur_vdecl_va);
                if (g.cur_vdecl_obj) g.cur_vdecl_obj->ref_count++;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[89] = th("Dev::SetFVF", [](X86Context* c) {
            uint32_t v = stack_arg(c, 1);
            auto& g = g_d3d();
            if (g.cur_fvf != v || g.cur_vdecl_va != 0) {
                std::lock_guard<std::mutex> lk(g.mtx);
                g.cur_fvf = v;
                g.cur_vdecl_va = 0;
                g.cur_vdecl_obj.reset();
                g.pso_dirty = true;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[90] = th("Dev::GetFVF", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1); if (p) mem_w32(p, g_d3d().cur_fvf);
            ret_stdcall(c, 2, S_OK_VAL);
        });

        // 91: CreateVertexShader(this, pFunction, ppShader)
        vt[91] = th("Dev::CreateVertexShader", [](X86Context* c) {
            uint32_t pfunc = stack_arg(c, 1), pp = stack_arg(c, 2);
            uint32_t cid = resolve_shader_from_pfunc(pfunc);
            if (cid == 0) {
                if (pp) mem_w32(pp, 0);
                ret_stdcall(c, 3, E_FAIL_VAL);
                return;
            }
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto sh = std::make_shared<ShaderHandleObj>();
            sh->id = g.next_id++;
            sh->compiled_id = cid;
            sh->is_pixel = false;
            g.shader_handles[sh->id] = sh;
            if (pp) mem_w32(pp, alloc_com_obj(g.vt_vs, sh->id));
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[92] = th("Dev::SetVertexShader", [](X86Context* c) {
            uint32_t v = stack_arg(c, 1);
            auto& g = g_d3d();
            if (g.cur_vs_va != v) {
                std::lock_guard<std::mutex> lk(g.mtx);
                g.cur_vs_va = v;
                g.cur_vs_obj.reset();
                if (v) {
                    auto it = g.shader_handles.find(get_com_id(v));
                    if (it != g.shader_handles.end()) {
                        auto cit = g.compiled_shaders.find(it->second->compiled_id);
                        if (cit != g.compiled_shaders.end()) g.cur_vs_obj = cit->second;
                    }
                }
                g.pso_dirty = true;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[93] = th("Dev::GetVertexShader", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp) {
                mem_w32(pp, g.cur_vs_va);
                if (g.cur_vs_va) {
                    if (auto it = g.shader_handles.find(get_com_id(g.cur_vs_va)); it != g.shader_handles.end())
                        it->second->ref_count++;
                }
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[94] = th("Dev::SetVertexShaderConstantF", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 256 && cnt > 0) {
                uint32_t n = std::min(cnt, 256u - reg);
                auto& g = g_d3d();
                void* dst = g.vs_const_f + reg * 4;
                const void* src = g_mem + pdata;
                if (g.vs_const_dirty) {
                    std::memcpy(dst, src, n * 16u);
                } else if (std::memcmp(dst, src, n * 16u) != 0) {
                    std::memcpy(dst, src, n * 16u);
                    g.vs_const_dirty = true;
                }
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[95] = th("Dev::GetVertexShaderConstantF", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 256) {
                uint32_t n = std::min(cnt, 256u - reg);
                std::memcpy(g_mem + pdata, g_d3d().vs_const_f + reg * 4, n * 16u);
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[96] = th("Dev::SetVertexShaderConstantI", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 16) std::memcpy(g_d3d().vs_const_i + reg * 4, g_mem + pdata, std::min(cnt, 16u - reg) * 16u);
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[97] = make_stub("Dev::GetVertexShaderConstantI", 4, S_OK_VAL);
        vt[98] = th("Dev::SetVertexShaderConstantB", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 16) std::memcpy(g_d3d().vs_const_b + reg, g_mem + pdata, std::min(cnt, 16u - reg) * 4u);
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[99] = make_stub("Dev::GetVertexShaderConstantB", 4, S_OK_VAL);

        vt[100] = th("Dev::SetStreamSource", [](X86Context* c) {
            uint32_t s = stack_arg(c, 1), vb = stack_arg(c, 2), off = stack_arg(c, 3), st = stack_arg(c, 4);
            if (s < 8) {
                auto& g = g_d3d();
                if (g.streams[s].vb_va != vb) {
                    std::lock_guard<std::mutex> lk(g.mtx);
                    if (s < 4) {
                        auto it = vb ? g.buffers.find(get_com_id(vb)) : g.buffers.end();
                        g.cur_vb_obj[s] = (it != g.buffers.end()) ? it->second : nullptr;
                        if (g.streams[s].stride != st) g.pso_dirty = true;
                    }
                    g.streams[s].vb_va = vb;
                    g.streams[s].offset = off;
                    g.streams[s].stride = st;
                } else {
                    if (s < 4 && g.streams[s].stride != st) g.pso_dirty = true;
                    g.streams[s].offset = off;
                    g.streams[s].stride = st;
                }
            }
            ret_stdcall(c, 5, S_OK_VAL);
        });
        vt[101] = th("Dev::GetStreamSource", [](X86Context* c) {
            uint32_t s = stack_arg(c, 1), ppvb = stack_arg(c, 2), poff = stack_arg(c, 3), pst = stack_arg(c, 4);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (s < 8) {
                uint32_t vb = g.streams[s].vb_va;
                if (ppvb) {
                    mem_w32(ppvb, vb);
                    if (vb) {
                        if (auto it = g.buffers.find(get_com_id(vb)); it != g.buffers.end())
                            it->second->ref_count++;
                    }
                }
                if (poff) mem_w32(poff, g.streams[s].offset);
                if (pst)  mem_w32(pst,  g.streams[s].stride);
            }
            ret_stdcall(c, 5, S_OK_VAL);
        });
        vt[102] = th("Dev::SetStreamSourceFreq", [](X86Context* c) {
            uint32_t s = stack_arg(c, 1), freq = stack_arg(c, 2);
            if (s < 8) {
                auto& g = g_d3d();
                if (g.streams[s].freq != freq) {
                    g.streams[s].freq = freq;
                    if (s < 4) g.pso_dirty = true;
                }
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[103] = th("Dev::GetStreamSourceFreq", [](X86Context* c) {
            uint32_t s = stack_arg(c, 1), pf = stack_arg(c, 2);
            if (s < 8 && pf) mem_w32(pf, g_d3d().streams[s].freq);
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[104] = th("Dev::SetIndices", [](X86Context* c) {
            uint32_t v = stack_arg(c, 1);
            auto& g = g_d3d();
            if (g.cur_ib_va != v) {
                std::lock_guard<std::mutex> lk(g.mtx);
                g.cur_ib_va = v;
                auto it = v ? g.buffers.find(get_com_id(v)) : g.buffers.end();
                g.cur_ib_obj = (it != g.buffers.end()) ? it->second : nullptr;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[105] = th("Dev::GetIndices", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp) {
                mem_w32(pp, g.cur_ib_va);
                if (g.cur_ib_obj) g.cur_ib_obj->ref_count++;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });

        // 106: CreatePixelShader(this, pFunction, ppShader)
        vt[106] = th("Dev::CreatePixelShader", [](X86Context* c) {
            uint32_t pfunc = stack_arg(c, 1), pp = stack_arg(c, 2);
            uint32_t cid = resolve_shader_from_pfunc(pfunc);
            if (cid == 0) {
                if (pp) mem_w32(pp, 0);
                ret_stdcall(c, 3, E_FAIL_VAL);
                return;
            }
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            auto sh = std::make_shared<ShaderHandleObj>();
            sh->id = g.next_id++;
            sh->compiled_id = cid;
            sh->is_pixel = true;
            g.shader_handles[sh->id] = sh;
            if (pp) mem_w32(pp, alloc_com_obj(g.vt_ps, sh->id));
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[107] = th("Dev::SetPixelShader", [](X86Context* c) {
            uint32_t v = stack_arg(c, 1);
            auto& g = g_d3d();
            if (g.cur_ps_va != v) {
                std::lock_guard<std::mutex> lk(g.mtx);
                g.cur_ps_va = v;
                g.cur_ps_obj.reset();
                if (v) {
                    auto it = g.shader_handles.find(get_com_id(v));
                    if (it != g.shader_handles.end()) {
                        auto cit = g.compiled_shaders.find(it->second->compiled_id);
                        if (cit != g.compiled_shaders.end()) g.cur_ps_obj = cit->second;
                    }
                }
                g.pso_dirty = true;
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[108] = th("Dev::GetPixelShader", [](X86Context* c) {
            uint32_t pp = stack_arg(c, 1);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp) {
                mem_w32(pp, g.cur_ps_va);
                if (g.cur_ps_va) {
                    if (auto it = g.shader_handles.find(get_com_id(g.cur_ps_va)); it != g.shader_handles.end())
                        it->second->ref_count++;
                }
            }
            ret_stdcall(c, 2, S_OK_VAL);
        });
        vt[109] = th("Dev::SetPixelShaderConstantF", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 224 && cnt > 0) {
                uint32_t n = std::min(cnt, 224u - reg);
                auto& g = g_d3d();
                void* dst = g.ps_const_f + reg * 4;
                const void* src = g_mem + pdata;
                if (g.ps_const_dirty) {
                    std::memcpy(dst, src, n * 16u);
                } else if (std::memcmp(dst, src, n * 16u) != 0) {
                    std::memcpy(dst, src, n * 16u);
                    g.ps_const_dirty = true;
                }
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[110] = th("Dev::GetPixelShaderConstantF", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 224) {
                uint32_t n = std::min(cnt, 224u - reg);
                std::memcpy(g_mem + pdata, g_d3d().ps_const_f + reg * 4, n * 16u);
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[111] = th("Dev::SetPixelShaderConstantI", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 16) std::memcpy(g_d3d().ps_const_i + reg * 4, g_mem + pdata, std::min(cnt, 16u - reg) * 16u);
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[112] = make_stub("Dev::GetPixelShaderConstantI", 4, S_OK_VAL);
        vt[113] = th("Dev::SetPixelShaderConstantB", [](X86Context* c) {
            uint32_t reg = stack_arg(c, 1), pdata = stack_arg(c, 2), cnt = stack_arg(c, 3);
            if (pdata && reg < 16) std::memcpy(g_d3d().ps_const_b + reg, g_mem + pdata, std::min(cnt, 16u - reg) * 4u);
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[114] = make_stub("Dev::GetPixelShaderConstantB", 4, S_OK_VAL);
        vt[115] = make_stub("Dev::DrawRectPatch", 4, S_OK_VAL);
        vt[116] = make_stub("Dev::DrawTriPatch", 4, S_OK_VAL);
        vt[117] = make_stub("Dev::DeletePatch", 2, S_OK_VAL);
        vt[118] = th("Dev::CreateQuery", [](X86Context* c) {
            uint32_t qtype = stack_arg(c, 1), pp = stack_arg(c, 2);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            if (!pp) { ret_stdcall(c, 3, S_OK_VAL); return; } // Query support probe!
            auto q = std::make_shared<QueryObj>();
            q->id = g.next_id++;
            q->type = qtype;
            g.queries[q->id] = q;
            mem_w32(pp, alloc_com_obj(g.vt_query, q->id));
            ret_stdcall(c, 3, S_OK_VAL);
        });
        m.vt_device = d.create_com_vtable(vt);
    }

    // ---- IDirect3D9 (17 slots: 0..16) ----
    {
        std::vector<uint32_t> vt(17);
        vt[0] = make_stub("D3D9::QI", 3, S_OK_VAL);
        vt[1] = make_stub("D3D9::AddRef", 1, 2);
        vt[2] = make_stub("D3D9::Release", 1, 1);
        vt[3] = make_stub("D3D9::RegisterSoftwareDevice", 2, S_OK_VAL);
        vt[4] = make_stub("D3D9::GetAdapterCount", 1, 1);
        vt[5] = th("D3D9::GetAdapterIdentifier", [](X86Context* c) {
            uint32_t p = stack_arg(c, 3);
            if (p) {
                std::memset(g_mem + p, 0, 1096);
                std::strncpy(reinterpret_cast<char*>(g_mem + p + 0), "AppleMetalD3D9", 511);
                std::strncpy(reinterpret_cast<char*>(g_mem + p + 512), "Apple Silicon Native Metal GPU", 511);
                std::strncpy(reinterpret_cast<char*>(g_mem + p + 1024), "\\\\.\\DISPLAY1", 31);
                mem_w32(p + 1056, 0x00010000u); // DriverVersion Low
                mem_w32(p + 1060, 0x00090000u); // DriverVersion High
                mem_w32(p + 1064, 0x10DEu);     // VendorId (NVIDIA-compatible for Burnout SM3/INTZ fast paths!)
                mem_w32(p + 1068, 0x0611u);     // DeviceId (GeForce 8800 GT — Burnout's reference SM3.0 card!)
                mem_w32(p + 1072, 0);
                mem_w32(p + 1076, 1);
            }
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[6] = th("D3D9::GetAdapterModeCount", [](X86Context* c) {
            uint32_t fmt = stack_arg(c, 2);
            uint32_t cnt = (fmt == D3DFMT_X8R8G8B8 || fmt == D3DFMT_A8R8G8B8)
                               ? static_cast<uint32_t>(get_native_display_modes().size()) : 0u;
            ret_stdcall(c, 3, cnt);
        });
        vt[7] = th("D3D9::EnumAdapterModes", [](X86Context* c) {
            uint32_t fmt = stack_arg(c, 2), mode = stack_arg(c, 3), pm = stack_arg(c, 4);
            auto modes = get_native_display_modes();
            if (mode >= modes.size() || !pm) { ret_stdcall(c, 5, D3DERR_INVALIDCALL); return; }
            mem_w32(pm + 0, modes[mode].width);
            mem_w32(pm + 4, modes[mode].height);
            mem_w32(pm + 8, modes[mode].refresh_hz);
            mem_w32(pm + 12, fmt);
            ret_stdcall(c, 5, S_OK_VAL);
        });
        vt[8] = th("D3D9::GetAdapterDisplayMode", [](X86Context* c) {
            uint32_t pm = stack_arg(c, 2);
            if (pm) {
                auto dm = get_native_desktop_mode();
                mem_w32(pm + 0, dm.width);
                mem_w32(pm + 4, dm.height);
                mem_w32(pm + 8, dm.refresh_hz);
                mem_w32(pm + 12, D3DFMT_X8R8G8B8);
            }
            ret_stdcall(c, 3, S_OK_VAL);
        });
        vt[9] = make_stub("D3D9::CheckDeviceType", 6, S_OK_VAL);
        vt[10] = th("D3D9::CheckDeviceFormat", [](X86Context* c) {
            uint32_t fmt = stack_arg(c, 6);
            // Explicitly decline RAWZ/DF16/DF24 so Burnout cleanly selects INTZ depth-as-texture!
            if (fmt == D3DFMT_RAWZ || fmt == D3DFMT_DF16 || fmt == D3DFMT_DF24 || fmt == D3DFMT_ATI1 || fmt == D3DFMT_ATI2) {
                ret_stdcall(c, 7, D3DERR_NOTAVAILABLE);
                return;
            }
            ret_stdcall(c, 7, S_OK_VAL);
        });
        vt[11] = th("D3D9::CheckDeviceMultiSampleType", [](X86Context* c) {
            uint32_t fmt = stack_arg(c, 3);
            uint32_t ms = stack_arg(c, 5), pq = stack_arg(c, 6);
            auto& g = g_d3d();
            g.init_metal_device();
            if (ms <= 1) {
                if (pq) mem_w32(pq, 1);
                ret_stdcall(c, 7, S_OK_VAL);
                return;
            }
            bool fmt_ok = (fmt != D3DFMT_INTZ && fmt != D3DFMT_NULL &&
                           fmt != D3DFMT_RAWZ && fmt != D3DFMT_DF16 && fmt != D3DFMT_DF24 &&
                           !is_compressed_format(fmt));
            bool supported = fmt_ok && g.dev && [g.dev supportsTextureSampleCount:ms];
            if (pq) mem_w32(pq, supported ? 1u : 0u);
            ret_stdcall(c, 7, supported ? S_OK_VAL : D3DERR_NOTAVAILABLE);
        });
        vt[12] = make_stub("D3D9::CheckDepthStencilMatch", 6, S_OK_VAL);
        vt[13] = make_stub("D3D9::CheckDeviceFormatConversion", 5, S_OK_VAL);
        vt[14] = th("D3D9::GetDeviceCaps", [](X86Context* c) {
            write_d3dcaps9(stack_arg(c, 3));
            ret_stdcall(c, 4, S_OK_VAL);
        });
        vt[15] = make_stub("D3D9::GetAdapterMonitor", 2, 0x00010001u);
        vt[16] = th("D3D9::CreateDevice", [](X86Context* c) {
            // (this, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters, ppReturnedDevice)
            uint32_t hwnd = stack_arg(c, 3);
            uint32_t pp = stack_arg(c, 5);
            uint32_t ppdev = stack_arg(c, 6);
            auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
            g.focus_hwnd = hwnd;
            register_current_thread_label("BP_Render_Main");
            g.init_metal_device();
            g.init_default_render_states();
            uint32_t w = 1280, h = 720;
            uint32_t ms_type = 0;
            if (pp) {
                uint32_t pw = mem_r32(pp + 0), ph = mem_r32(pp + 4);
                if (pw > 0 && ph > 0) { w = pw; h = ph; }
                ms_type = mem_r32(pp + 16);
                // Write back actual backbuffer dimensions if 0
                mem_w32(pp + 0, w);
                mem_w32(pp + 4, h);
                if (mem_r32(pp + 8) == 0) mem_w32(pp + 8, D3DFMT_A8R8G8B8);
            }
            uint8_t ms = normalize_sample_count(g.dev, ms_type);
            if (!g.device_va) g.device_va = alloc_com_obj(g.vt_device, 1);
            g.create_backbuffers(w, h, ms);
            if (ppdev) mem_w32(ppdev, g.device_va);
            std::fprintf(stderr, "[D3D9/Metal] CreateDevice(%ux%u, MSAA=%ux, hwnd=0x%X) -> IDirect3DDevice9 0x%08X\n",
                         w, h, g.bb_sample_count, hwnd, g.device_va);
            ret_stdcall(c, 7, S_OK_VAL);
        });
        m.vt_d3d9 = d.create_com_vtable(vt);
    }
}

}  // namespace

void request_d3d9_frame_inspect() {
    g_inspect_requested.store(true);
    std::fprintf(stderr, "[D3D9/Inspector] Live frame capture armed (Cmd+Shift+D) — will dump next frame\n");
}

void request_d3d9_perf_report() {
    g_perf_requested.store(true);
    std::fprintf(stderr, "[PERF] Live 120-frame performance capture armed (Cmd+Shift+P)\n");
}

void record_frame_pacer_sleep_ns(uint64_t ns) {
    g_pacer_sleep_ns.fetch_add(ns, std::memory_order_relaxed);
}

void register_thread_label_for_tid(uint64_t mach_tid, const std::string& label) {
    if (mach_tid && !label.empty()) {
        std::lock_guard<std::mutex> lk(g_thread_label_mtx);
        g_thread_labels[mach_tid] = label;
    }
}

void register_current_thread_label(const std::string& label) {
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    register_thread_label_for_tid(tid, label);
}

void prewarm_d3d9_metal() {
    std::thread([]() {
        @autoreleasepool {
            g_d3d().init_metal_device();
        }
    }).detach();
}

void shutdown_d3d9_metal() {
    g_d3d().flush_binary_archive(false);
}

void register_d3d9() {
    auto& d = Dispatch::instance();

    d.register_import("d3d9.dll", "Direct3DCreate9", [](X86Context* c) {
        uint32_t sdk = stack_arg(c, 0);
        build_all_vtables();
        auto& g = g_d3d();
        g.init_metal_device();
        std::lock_guard<std::mutex> lk(g.mtx);
        if (!g.d3d9_va) g.d3d9_va = alloc_com_obj(g.vt_d3d9, 1);
        std::fprintf(stderr, "[D3D9/Metal] Direct3DCreate9(SDK=0x%X) -> 0x%08X\n", sdk, g.d3d9_va);
        ret_stdcall(c, 1, g.d3d9_va);
    });

    d.register_import("d3d9.dll", "D3DPERF_GetStatus", [](X86Context* c) {
        ret_stdcall(c, 0, 0);
    });

    // D3DXCompileShader(pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile, Flags, ppShader, ppErrorMsgs, ppConstantTable)
    d.register_import("d3dx9_37.dll", "D3DXCompileShader", [](X86Context* c) {
        uint32_t src_va = stack_arg(c, 0);
        uint32_t src_len = stack_arg(c, 1);
        uint32_t defines_va = stack_arg(c, 2);
        // pInclude = arg 3
        std::string entry = read_guest_cstr(stack_arg(c, 4));
        std::string profile = read_guest_cstr(stack_arg(c, 5));
        // Flags = arg 6
        uint32_t pp_shader = stack_arg(c, 7);
        uint32_t pp_errors = stack_arg(c, 8);
        uint32_t pp_ctable = stack_arg(c, 9);

        if (pp_errors) mem_w32(pp_errors, 0);
        if (pp_shader) mem_w32(pp_shader, 0);
        if (pp_ctable) mem_w32(pp_ctable, 0);

        if (!src_va || src_len == 0) {
            ret_stdcall(c, 10, E_FAIL_VAL);
            return;
        }
        std::string src(reinterpret_cast<const char*>(g_mem + src_va), src_len);

        std::vector<std::pair<std::string, std::string>> macros;
        std::string cache_key = entry + "|" + profile + "|";
        if (defines_va) {
            for (int i = 0; i < 64; ++i) {
                uint32_t name_va = mem_r32(defines_va + i * 8u);
                uint32_t def_va  = mem_r32(defines_va + i * 8u + 4u);
                if (!name_va) break;
                std::string k = read_guest_cstr(name_va);
                std::string v = def_va ? read_guest_cstr(def_va) : "1";
                macros.push_back({k, v});
                cache_key += k + "=" + v + ";";
            }
        }
        cache_key += "|" + std::to_string(std::hash<std::string>{}(src));

        build_all_vtables();
        auto& g = g_d3d();
        g.init_metal_device();

        std::shared_ptr<CompiledShaderObj> cs;
        id<MTLDevice> mtl_dev = nil;
        {
            std::lock_guard<std::mutex> lk(g.mtx);
            mtl_dev = g.dev;
            auto cit = g.shader_source_cache.find(cache_key);
            if (cit != g.shader_source_cache.end() && g.compiled_shaders.count(cit->second)) {
                cs = g.compiled_shaders[cit->second];
            }
        }

        if (!cs) {
            auto tr = bp::d3d9::transpile_hlsl_to_msl(src, entry, profile, macros);
            if (!tr.ok) {
                std::fprintf(stderr, "[D3DX] Transpile FAILED (%s/%s): %s\n",
                             entry.c_str(), profile.c_str(), tr.error_msg.c_str());
                ret_stdcall(c, 10, E_FAIL_VAL);
                return;
            }
            cs = std::make_shared<CompiledShaderObj>();
            cs->is_pixel = tr.is_pixel;
            cs->max_const_reg = compute_max_const_reg(tr);
            cs->debug_label = make_shader_debug_label(entry, profile, tr);
            cs->tr = std::move(tr);

            {
                std::lock_guard<std::mutex> lk(g.mtx);
                cs->obj_id = g.next_id++;
                auto blob = serialize_shader_blob(*cs, g.session_nonce);
                cs->guest_blob_size = static_cast<uint32_t>(blob.size());
                cs->guest_blob_va = GuestMemory::instance().heap_alloc(cs->guest_blob_size, false);
                std::memcpy(g_mem + cs->guest_blob_va, blob.data(), blob.size());
                for (const auto& rc : cs->tr.constants) {
                    uint32_t nva = GuestMemory::instance().alloc_com_mem(static_cast<uint32_t>(rc.name.size() + 1u), 4u);
                    std::memcpy(g_mem + nva, rc.name.c_str(), rc.name.size() + 1u);
                    cs->const_name_vas.push_back(nva);
                }
                cs->const_table_va = alloc_com_obj(g.vt_ctable, cs->obj_id);
                g.compiled_shaders[cs->obj_id] = cs;
                g.shader_source_cache[cache_key] = cs->obj_id;
                uint64_t h = 0; std::memcpy(&h, blob.data() + 16, 8);
                g.shader_blob_cache[h] = cs->obj_id;
            }

            kick_async_metal_compile(mtl_dev, cs, entry + "/" + profile);
        }

        {
            std::lock_guard<std::mutex> lk(g.mtx);
            if (pp_shader) {
                auto buf = std::make_shared<D3DXBufferObj>();
                buf->data_va = cs->guest_blob_va;
                buf->size = cs->guest_blob_size;
                buf->shader_id = cs->obj_id;
                uint32_t bid = g.next_id++;
                g.d3dx_bufs[bid] = buf;
                mem_w32(pp_shader, alloc_com_obj(g.vt_d3dxbuf, bid));
            }
            if (pp_ctable) {
                mem_w32(pp_ctable, cs->const_table_va);
            }
        }
        ret_stdcall(c, 10, S_OK_VAL);
    });

    // D3DXGetShaderConstantTable(pFunction, ppConstantTable)
    d.register_import("d3dx9_37.dll", "D3DXGetShaderConstantTable", [](X86Context* c) {
        uint32_t pfunc = stack_arg(c, 0);
        uint32_t ppct = stack_arg(c, 1);
        uint32_t sid = resolve_shader_from_pfunc(pfunc);
        auto& g = g_d3d(); std::lock_guard<std::mutex> lk(g.mtx);
        if (sid && ppct && g.compiled_shaders.count(sid)) {
            mem_w32(ppct, g.compiled_shaders[sid]->const_table_va);
            ret_stdcall(c, 2, S_OK_VAL);
            return;
        }
        if (ppct) mem_w32(ppct, 0);
        ret_stdcall(c, 2, E_FAIL_VAL);
    });
}

}  // namespace bp::win32
