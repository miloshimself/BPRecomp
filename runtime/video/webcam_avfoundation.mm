#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#include "webcam_avfoundation.h"
#include "dispatch.h"
#include "memory.h"
#include "win32_common.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bp::video {

using bp::Dispatch;
using bp::GuestMemory;
using ::X86Context;
using bp::win32::read_guest_cstr;
using bp::win32::read_guest_wstr_utf8;
using bp::win32::ret_stdcall;
using bp::win32::stack_arg;
using bp::win32::write_guest_wstr;

namespace {

// ============================================================================
// DirectShow GUIDs (little-endian binary layout matching Windows GUID struct)
// ============================================================================
constexpr uint8_t kCLSID_FilterGraph[16] = {
    0xB3, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11,
    0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70
};
constexpr uint8_t kCLSID_CaptureGraphBuilder2[16] = {
    0xE1, 0xB6, 0x87, 0xBF, 0x27, 0x8C, 0xD0, 0x11,
    0xB3, 0xF0, 0x00, 0xAA, 0x00, 0x37, 0x61, 0xC5
};
constexpr uint8_t kCLSID_SystemDeviceEnum[16] = {
    0x10, 0x5D, 0xBE, 0x62, 0xEB, 0x60, 0xD0, 0x11,
    0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86
};
constexpr uint8_t kCLSID_VideoInputDeviceCategory[16] = {
    0x10, 0xB3, 0x0B, 0x86, 0x01, 0x5D, 0xD0, 0x11,
    0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86
};

constexpr uint8_t kIID_IUnknown[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46
};
constexpr uint8_t kIID_IGraphBuilder[16] = {
    0xA9, 0x68, 0xA8, 0x56, 0xD4, 0x0A, 0xCE, 0x11,
    0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70
};
constexpr uint8_t kIID_IFilterGraph[16] = {
    0x9F, 0x68, 0xA8, 0x56, 0xD4, 0x0A, 0xCE, 0x11,
    0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70
};
constexpr uint8_t kIID_ICaptureGraphBuilder2[16] = {
    0xE0, 0xA4, 0xE5, 0x93, 0x50, 0x2D, 0xD2, 0x11,
    0xAB, 0xFA, 0x00, 0xA0, 0xC9, 0xC6, 0xE3, 0x8D
};
constexpr uint8_t kIID_ICreateDevEnum[16] = {
    0x22, 0x08, 0x84, 0x29, 0x84, 0x5B, 0xD0, 0x11,
    0xBD, 0x3B, 0x00, 0xA0, 0xC9, 0x11, 0xCE, 0x86
};
constexpr uint8_t kIID_IMediaControl[16] = {
    0xB1, 0x68, 0xA8, 0x56, 0xD4, 0x0A, 0xCE, 0x11,
    0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70
};
constexpr uint8_t kIID_IMediaEventEx[16] = {
    0xB6, 0x68, 0xA8, 0x56, 0xD4, 0x0A, 0xCE, 0x11,
    0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70
};
constexpr uint8_t kIID_IBaseFilter[16] = {
    0x95, 0x68, 0xA8, 0x56, 0xD4, 0x0A, 0xCE, 0x11,
    0xB0, 0x3A, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70
};
constexpr uint8_t kIID_IAMStreamConfig[16] = {
    0x40, 0x33, 0xE1, 0xC6, 0xAC, 0x30, 0xD0, 0x11,
    0xA1, 0x8C, 0x00, 0xA0, 0xC9, 0x11, 0x89, 0x56
};
constexpr uint8_t kIID_IPropertyBag[16] = {
    0x00, 0x2A, 0x27, 0x55, 0xCB, 0x42, 0xCE, 0x11,
    0x81, 0x35, 0x00, 0xAA, 0x00, 0x4B, 0xB8, 0x51
};

constexpr uint8_t kMEDIATYPE_Video[16] = {
    0x76, 0x69, 0x64, 0x73, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
};
constexpr uint8_t kMEDIASUBTYPE_RGB24[16] = {
    0x7D, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11,
    0x9F, 0x53, 0x00, 0x20, 0xAF, 0x0B, 0xA7, 0x70
};
constexpr uint8_t kFORMAT_VideoInfo[16] = {
    0x80, 0x9F, 0x58, 0x05, 0x56, 0xC3, 0xCE, 0x11,
    0xBF, 0x01, 0x00, 0xAA, 0x00, 0x55, 0x59, 0x5A
};

// Burnout Paradise internal CBaseVideoRenderer addresses — resolved dynamically from the
// loaded PE image so all v1.1.0.0 build variants (0x009AA265, 0x009AA04B, etc.) work cleanly.
uint32_t g_bp_config_webcam_path_va = 0u;
uint32_t g_bp_renderer_vtable_va    = 0u;
uint32_t g_bp_renderer_check_mt_va  = 0u;
uint32_t g_bp_renderer_set_mt_va    = 0u;
uint32_t g_bp_renderer_do_sample_va = 0u;
std::once_flag g_bp_webcam_addrs_once;

void resolve_webcam_pe_addrs() {
    std::call_once(g_bp_webcam_addrs_once, []() {
        const auto& mem = GuestMemory::instance();
        g_bp_renderer_check_mt_va = mem.find_text_pattern_unique(
            "53 56 8B 74 24 0C 85 F6 57 8B D9 BF 05 40 00 80 75 09 8D 47 FE 5F 5E 5B C2 04 00 "
            "8D 46 2C 68 ?? ?? ?? ?? 50 E8 ?? ?? ?? ?? 83 C4 08 85 C0 75 0B 5F 5E B8 57 00 07 80");
        g_bp_renderer_set_mt_va = mem.find_text_pattern_unique(
            "8B 44 24 04 56 8B F1 8B 48 44 8B 51 34 89 96 60 01 00 00 "
            "8B 41 38 99 33 C2 2B C2 89 86 64 01 00 00 8B 86 70 01 00 00 83 F8 14");
        g_bp_renderer_do_sample_va = mem.find_text_pattern_unique(
            "8B 81 68 01 00 00 8B 91 70 01 00 00 50 8B 81 6C 01 00 00 "
            "52 50 8B 44 24 10 E8 ?? ?? ?? ?? C2 04 00");

        if (uint32_t ref_va = mem.find_text_pattern_unique(
                "8D 84 24 58 01 00 00 68 ?? ?? ?? ?? 50 E8 ?? ?? ?? ?? "
                "83 C4 08 85 C0 74 23 8B 44 24 14 8B 08 53")) {
            g_bp_config_webcam_path_va = mem_r32(ref_va + 8u);
        }

        if (g_bp_renderer_set_mt_va && g_bp_renderer_do_sample_va && g_bp_renderer_check_mt_va &&
            mem.rdata_va() != 0u && mem.rdata_size() >= 0xB4u) {
            uint32_t found_vt = 0u;
            uint32_t matches = 0u;
            uint32_t rva = mem.rdata_va();
            uint32_t rend = rva + mem.rdata_size() - 0xB4u;
            for (uint32_t p = rva; p <= rend; p += 4u) {
                if (mem_r32(p + 0x90u) == g_bp_renderer_set_mt_va &&
                    mem_r32(p + 0xACu) == g_bp_renderer_do_sample_va &&
                    mem_r32(p + 0xB0u) == g_bp_renderer_check_mt_va) {
                    found_vt = p;
                    ++matches;
                }
            }
            if (matches == 1u) {
                g_bp_renderer_vtable_va = found_vt;
            }
        }
    });
}

constexpr uint32_t kS_OK             = 0x00000000u;
constexpr uint32_t kS_FALSE          = 0x00000001u;
constexpr uint32_t kE_NOINTERFACE    = 0x80004002u;
constexpr uint32_t kE_POINTER        = 0x80004003u;
constexpr uint32_t kE_ABORT          = 0x80004004u;
constexpr uint32_t kE_FAIL           = 0x80004005u;
constexpr uint32_t kE_INVALIDARG     = 0x80070057u;

// Default capture format (Burnout scores 320x240 RGB24 at 18/20 and natively 2x2 downsamples to 160x120)
constexpr int kDefaultCaptureWidth  = 320;
constexpr int kDefaultCaptureHeight = 240;

bool guid_eq(const uint8_t* a, const uint8_t* b) {
    return a && b && std::memcmp(a, b, 16) == 0;
}

bool guid_eq_va(uint32_t va, const uint8_t* b) {
    return va != 0 && std::memcmp(g_mem + va, b, 16) == 0;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Allocate a Windows BSTR in guest memory (length prefix in UTF-16 bytes at ptr-4)
uint32_t alloc_guest_bstr(const std::string& utf8) {
    std::vector<uint16_t> u16;
    u16.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        uint8_t c = static_cast<uint8_t>(utf8[i]);
        uint32_t cp = 0;
        if (c < 0x80u) {
            cp = c;
            i += 1;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < utf8.size()) {
            cp = ((c & 0x1Fu) << 6) | (static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < utf8.size()) {
            cp = ((c & 0x0Fu) << 12) | ((static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<uint8_t>(utf8[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < utf8.size()) {
            cp = ((c & 0x07u) << 18) | ((static_cast<uint8_t>(utf8[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<uint8_t>(utf8[i + 2]) & 0x3Fu) << 6) | (static_cast<uint8_t>(utf8[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            cp = '?';
            i += 1;
        }
        if (cp <= 0xFFFFu) {
            u16.push_back(static_cast<uint16_t>(cp));
        } else {
            cp -= 0x10000u;
            u16.push_back(static_cast<uint16_t>(0xD800u + (cp >> 10)));
            u16.push_back(static_cast<uint16_t>(0xDC00u + (cp & 0x3FFu)));
        }
    }
    uint32_t byte_len = static_cast<uint32_t>(u16.size() * 2u);
    uint32_t base = GuestMemory::instance().heap_alloc(4u + byte_len + 2u, true);
    if (!base) return 0;
    mem_w32(base, byte_len);
    for (size_t k = 0; k < u16.size(); ++k) {
        mem_w16(base + 4u + static_cast<uint32_t>(k * 2u), u16[k]);
    }
    mem_w16(base + 4u + byte_len, 0u);
    return base + 4u;
}

// Allocate AM_MEDIA_TYPE + VIDEOINFOHEADER in guest heap (freed by Burnout's DeleteMediaType via CoTaskMemFree)
uint32_t alloc_rgb24_media_type(int width, int height) {
    constexpr uint32_t kAMMediaTypeSize = 0x48u; // 72 bytes
    constexpr uint32_t kVideoInfoSize   = 0x58u; // 88 bytes

    uint32_t pmt = GuestMemory::instance().heap_alloc(kAMMediaTypeSize, true);
    uint32_t vih = GuestMemory::instance().heap_alloc(kVideoInfoSize, true);
    if (!pmt || !vih) {
        if (pmt) GuestMemory::instance().heap_free(pmt);
        if (vih) GuestMemory::instance().heap_free(vih);
        return 0;
    }

    uint32_t stride = static_cast<uint32_t>(((width * 3) + 3) & ~3);
    uint32_t image_bytes = stride * static_cast<uint32_t>(height);

    // AM_MEDIA_TYPE
    std::memcpy(g_mem + pmt + 0x00, kMEDIATYPE_Video, 16);
    std::memcpy(g_mem + pmt + 0x10, kMEDIASUBTYPE_RGB24, 16);
    mem_w32(pmt + 0x20, 1u);               // bFixedSizeSamples
    mem_w32(pmt + 0x24, 0u);               // bTemporalCompression
    mem_w32(pmt + 0x28, image_bytes);      // lSampleSize
    std::memcpy(g_mem + pmt + 0x2C, kFORMAT_VideoInfo, 16);
    mem_w32(pmt + 0x3C, 0u);               // pUnk
    mem_w32(pmt + 0x40, kVideoInfoSize);   // cbFormat
    mem_w32(pmt + 0x44, vih);              // pbFormat

    // VIDEOINFOHEADER
    mem_w32(vih + 0x00, 0);
    mem_w32(vih + 0x04, 0);
    mem_w32(vih + 0x08, static_cast<uint32_t>(width));
    mem_w32(vih + 0x0C, static_cast<uint32_t>(height));
    mem_w32(vih + 0x10, 0);
    mem_w32(vih + 0x14, 0);
    mem_w32(vih + 0x18, static_cast<uint32_t>(width));
    mem_w32(vih + 0x1C, static_cast<uint32_t>(height));
    mem_w32(vih + 0x20, image_bytes * 8u * 30u); // dwBitRate
    mem_w32(vih + 0x24, 0u);                     // dwBitErrorRate
    mem_w64(vih + 0x28, 333333ULL);              // AvgTimePerFrame (30 fps)

    // BITMAPINFOHEADER at +0x30
    mem_w32(vih + 0x30, 40u);                    // biSize
    mem_w32(vih + 0x34, static_cast<uint32_t>(width));  // biWidth
    mem_w32(vih + 0x38, static_cast<uint32_t>(height)); // biHeight (>0 = bottom-up RGB24; required by func_00839CE0)
    mem_w16(vih + 0x3C, 1u);                     // biPlanes
    mem_w16(vih + 0x3E, 24u);                    // biBitCount
    mem_w32(vih + 0x40, 0u);                     // biCompression (BI_RGB)
    mem_w32(vih + 0x44, image_bytes);            // biSizeImage
    return pmt;
}

void free_media_type(uint32_t pmt) {
    if (!pmt) return;
    uint32_t vih = mem_r32(pmt + 0x44);
    if (vih) GuestMemory::instance().heap_free(vih);
    GuestMemory::instance().heap_free(pmt);
}

// Helper to call a guest __thiscall member function with 1 stack argument (callee cleans 4 bytes)
uint32_t call_guest_thiscall_1(X86Context* caller_ctx, uint32_t fn_va, uint32_t this_va, uint32_t arg0) {
    X86Context sub = *caller_ctx;
    sub.ecx = this_va;
    push32(&sub, arg0);
    push32(&sub, 0x00000000u);
    Dispatch::instance().call_va(&sub, fn_va);
    return sub.eax;
}

struct CameraInfo {
    std::string unique_id;
    std::string friendly_name;
    bool is_default = false;
};

// Discover connected macOS cameras, placing the system default camera first
std::vector<CameraInfo> enumerate_macos_cameras() {
    std::vector<CameraInfo> result;
    @autoreleasepool {
        NSMutableArray<AVCaptureDeviceType>* types = [NSMutableArray arrayWithObjects:
            AVCaptureDeviceTypeBuiltInWideAngleCamera,
            nil];
        if (@available(macOS 14.0, *)) {
            [types addObject:AVCaptureDeviceTypeExternal];
            [types addObject:AVCaptureDeviceTypeContinuityCamera];
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [types addObject:AVCaptureDeviceTypeExternalUnknown];
#pragma clang diagnostic pop
        }

        AVCaptureDeviceDiscoverySession* session =
            [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
                                                                   mediaType:AVMediaTypeVideo
                                                                    position:AVCaptureDevicePositionUnspecified];
        AVCaptureDevice* def_dev = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
        NSString* def_uid = def_dev ? def_dev.uniqueID : nil;

        for (AVCaptureDevice* dev in session.devices) {
            if (!dev || !dev.connected) continue;
            CameraInfo ci;
            ci.unique_id = dev.uniqueID ? std::string(dev.uniqueID.UTF8String) : "";
            ci.friendly_name = dev.localizedName ? std::string(dev.localizedName.UTF8String) : "macOS Camera";
            ci.is_default = (def_uid != nil && [dev.uniqueID isEqualToString:def_uid]);
            result.push_back(std::move(ci));
        }

        // Put default camera first so index 0 is always the user's preferred macOS camera
        std::stable_sort(result.begin(), result.end(), [](const CameraInfo& a, const CameraInfo& b) {
            return a.is_default && !b.is_default;
        });
        if (!result.empty() && !result[0].is_default) {
            result[0].is_default = true;
        }
    }
    return result;
}

struct WebcamPrewarmState {
    std::mutex mtx;
    std::condition_variable cv;
    bool started = false;
    bool done = false;
    bool consumed = false;
    std::vector<CameraInfo> cameras;
};

WebcamPrewarmState& g_webcam_prewarm() {
    static WebcamPrewarmState* inst = new WebcamPrewarmState();
    return *inst;
}

std::vector<CameraInfo> get_boot_or_fresh_cameras() {
    auto& st = g_webcam_prewarm();
    std::unique_lock<std::mutex> lk(st.mtx);
    if (st.started && !st.consumed) {
        st.cv.wait(lk, [&]() { return st.done; });
        st.consumed = true;
        return st.cameras;
    }
    lk.unlock();
    return enumerate_macos_cameras();
}

// ============================================================================
// AVFoundation Live Frame Capture State
// ============================================================================
struct LiveCaptureState {
    std::mutex mtx;
    int width = kDefaultCaptureWidth;
    int height = kDefaultCaptureHeight;
    std::vector<uint8_t> bgr24_bottom_up; // Latest frame in bottom-up BGR24 (width * height * 3)
    uint64_t produced_seq = 0;
    uint64_t delivered_seq = 0;
    std::atomic<bool> active{false};
    std::atomic<bool> perm_requested{false};
    std::atomic<bool> perm_denied_logged{false};
};

}  // namespace

}  // namespace bp::video

@interface BPWebcamDelegate : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate> {
    std::vector<uint8_t> _scratch;
}
@property (nonatomic, assign) bp::video::LiveCaptureState* state;
@end

@implementation BPWebcamDelegate

- (void)captureOutput:(AVCaptureOutput*)output
didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
       fromConnection:(AVCaptureConnection*)connection {
    (void)output;
    (void)connection;
    bp::video::LiveCaptureState* st = self.state;
    if (!st || !st->active.load(std::memory_order_acquire)) return;

    CVImageBufferRef img = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!img) return;
    if (CVPixelBufferIsPlanar(img) || CVPixelBufferGetPixelFormatType(img) != kCVPixelFormatType_32BGRA) return;

    int dst_w = 0, dst_h = 0;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        dst_w = st->width;
        dst_h = st->height;
    }
    if (dst_w <= 0 || dst_h <= 0) return;

    CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
    const uint8_t* src_base = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(img));
    const size_t src_w = CVPixelBufferGetWidth(img);
    const size_t src_h = CVPixelBufferGetHeight(img);
    const size_t src_bpr = CVPixelBufferGetBytesPerRow(img);

    bool ok = false;
    if (src_base && src_w > 0 && src_h > 0) {
        const size_t dst_stride = static_cast<size_t>(((dst_w * 3) + 3) & ~3);
        const size_t needed = dst_stride * static_cast<size_t>(dst_h);
        if (_scratch.size() != needed) {
            _scratch.assign(needed, 0);
        }

        // Aspect-ratio-preserving center crop from source (e.g. 16:9 -> 4:3)
        double src_aspect = static_cast<double>(src_w) / static_cast<double>(src_h);
        double dst_aspect = static_cast<double>(dst_w) / static_cast<double>(dst_h);
        double crop_x = 0.0, crop_y = 0.0;
        double crop_w = static_cast<double>(src_w);
        double crop_h = static_cast<double>(src_h);
        if (src_aspect > dst_aspect + 0.01) {
            crop_w = static_cast<double>(src_h) * dst_aspect;
            crop_x = (static_cast<double>(src_w) - crop_w) * 0.5;
        } else if (src_aspect < dst_aspect - 0.01) {
            crop_h = static_cast<double>(src_w) / dst_aspect;
            crop_y = (static_cast<double>(src_h) - crop_h) * 0.5;
        }

        const double step_x = crop_w / static_cast<double>(dst_w);
        const double step_y = crop_h / static_cast<double>(dst_h);

        // Convert top-down 32BGRA -> bottom-up 24BGR with 2x2 area supersampling OUTSIDE st->mtx
        for (int dy = 0; dy < dst_h; ++dy) {
            double sy0 = crop_y + (static_cast<double>(dy) + 0.25) * step_y;
            double sy1 = crop_y + (static_cast<double>(dy) + 0.75) * step_y;
            size_t y0 = std::min<size_t>(static_cast<size_t>(std::max(0.0, sy0)), src_h - 1);
            size_t y1 = std::min<size_t>(static_cast<size_t>(std::max(0.0, sy1)), src_h - 1);
            const uint8_t* row0 = src_base + y0 * src_bpr;
            const uint8_t* row1 = src_base + y1 * src_bpr;

            uint8_t* dst_row = _scratch.data() + static_cast<size_t>(dst_h - 1 - dy) * dst_stride;

            for (int dx = 0; dx < dst_w; ++dx) {
                double sx0 = crop_x + (static_cast<double>(dx) + 0.25) * step_x;
                double sx1 = crop_x + (static_cast<double>(dx) + 0.75) * step_x;
                size_t x0 = std::min<size_t>(static_cast<size_t>(std::max(0.0, sx0)), src_w - 1);
                size_t x1 = std::min<size_t>(static_cast<size_t>(std::max(0.0, sx1)), src_w - 1);

                const uint8_t* p00 = row0 + x0 * 4;
                const uint8_t* p10 = row0 + x1 * 4;
                const uint8_t* p01 = row1 + x0 * 4;
                const uint8_t* p11 = row1 + x1 * 4;

                dst_row[dx * 3 + 0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0] + 2) >> 2); // B
                dst_row[dx * 3 + 1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1] + 2) >> 2); // G
                dst_row[dx * 3 + 2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2] + 2) >> 2); // R
            }
        }
        ok = true;
    }

    CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);

    if (ok) {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->bgr24_bottom_up.swap(_scratch);
        st->produced_seq++;
    }
}

@end

namespace bp::video {

namespace {

// ============================================================================
// Objective-C AVFoundation Session Wrapper
// ============================================================================
struct AVWebcamSession : public std::enable_shared_from_this<AVWebcamSession> {
    std::string device_uid;
    std::string friendly_name;
    LiveCaptureState capture;
    AVCaptureSession* session = nil;
    AVCaptureVideoDataOutput* video_output = nil;
    BPWebcamDelegate* delegate = nil;
    dispatch_queue_t queue = nullptr;
    std::mutex session_mtx;

    ~AVWebcamSession() {
        stop();
    }

    void start_locked() {
        if (session && session.running) return;
        @autoreleasepool {
            AVCaptureDevice* dev = nil;
            if (!device_uid.empty()) {
                NSString* uid = [NSString stringWithUTF8String:device_uid.c_str()];
                dev = [AVCaptureDevice deviceWithUniqueID:uid];
            }
            if (!dev) {
                dev = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
            }
            if (!dev) {
                std::fprintf(stderr, "[WEBCAM] No AVFoundation video device available\n");
                return;
            }

            NSError* err = nil;
            AVCaptureDeviceInput* input = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
            if (!input || err) {
                std::fprintf(stderr, "[WEBCAM] Failed to create AVCaptureDeviceInput: %s\n",
                             err ? err.localizedDescription.UTF8String : "unknown");
                return;
            }

            AVCaptureSession* s = [[AVCaptureSession alloc] init];
            [s beginConfiguration];

            // Add input BEFORE choosing sessionPreset so Continuity Camera / 1080p-only USB / OBS
            // virtual cameras don't get rejected by AVCaptureSessionPreset640x480!
            if (![s canAddInput:input]) {
                [s commitConfiguration];
                std::fprintf(stderr, "[WEBCAM] Cannot add camera input to AVCaptureSession\n");
                return;
            }
            [s addInput:input];

            if ([s canSetSessionPreset:AVCaptureSessionPreset640x480]) {
                s.sessionPreset = AVCaptureSessionPreset640x480;
            } else if ([s canSetSessionPreset:AVCaptureSessionPresetMedium]) {
                s.sessionPreset = AVCaptureSessionPresetMedium;
            }

            AVCaptureVideoDataOutput* out = [[AVCaptureVideoDataOutput alloc] init];
            out.alwaysDiscardsLateVideoFrames = YES;
            out.videoSettings = @{
                (NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA)
            };

            if (!queue) {
                queue = dispatch_queue_create("com.criterion.burnoutparadise.webcam", DISPATCH_QUEUE_SERIAL);
            }
            delegate = [[BPWebcamDelegate alloc] init];
            delegate.state = &capture;
            [out setSampleBufferDelegate:delegate queue:queue];

            if (![s canAddOutput:out]) {
                [s commitConfiguration];
                std::fprintf(stderr, "[WEBCAM] Cannot add video output to AVCaptureSession\n");
                return;
            }
            [s addOutput:out];
            [s commitConfiguration];

            video_output = out;
            session = s;
            capture.active.store(true, std::memory_order_release);
            [session startRunning];
            std::fprintf(stderr, "[WEBCAM] Started AVFoundation capture on '%s' (%dx%d BGR24)\n",
                         dev.localizedName.UTF8String, capture.width, capture.height);
        }
    }

    void start() {
        std::lock_guard<std::mutex> lk(session_mtx);
        if (session && session.running) return;
        capture.active.store(true, std::memory_order_release);

        @autoreleasepool {
            AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
            if (status == AVAuthorizationStatusAuthorized) {
                start_locked();
            } else if (status == AVAuthorizationStatusNotDetermined) {
                if (!capture.perm_requested.exchange(true)) {
                    std::fprintf(stderr, "[WEBCAM] Requesting macOS camera permission...\n");
                    std::weak_ptr<AVWebcamSession> weak_self = weak_from_this();
                    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
                        auto self = weak_self.lock();
                        if (!self) return;
                        if (granted) {
                            std::fprintf(stderr, "[WEBCAM] macOS camera permission granted!\n");
                            std::lock_guard<std::mutex> lk2(self->session_mtx);
                            if (self->capture.active.load(std::memory_order_acquire)) {
                                self->start_locked();
                            }
                        } else {
                            std::fprintf(stderr, "[WEBCAM] macOS camera permission denied by user.\n");
                        }
                    }];
                }
            } else {
                if (!capture.perm_denied_logged.exchange(true)) {
                    std::fprintf(stderr,
                        "[WEBCAM] Camera access denied/restricted. Enable Camera access for Burnout Paradise in "
                        "System Settings -> Privacy & Security -> Camera.\n");
                }
            }
        }
    }

    void stop() {
        capture.active.store(false, std::memory_order_release);
        dispatch_queue_t q_to_drain = nullptr;
        BPWebcamDelegate* old_delegate = nil;
        {
            std::lock_guard<std::mutex> lk(session_mtx);
            if (video_output) {
                [video_output setSampleBufferDelegate:nil queue:nil];
                video_output = nil;
            }
            if (session) {
                @autoreleasepool {
                    if (session.running) {
                        [session stopRunning];
                        std::fprintf(stderr, "[WEBCAM] Stopped AVFoundation capture\n");
                    }
                    session = nil;
                }
            }
            old_delegate = delegate;
            delegate = nil;
            q_to_drain = queue;
        }
        // Drain any in-flight captureOutput:didOutputSampleBuffer: blocks BEFORE clearing
        // delegate.state so the GCD thread never races on delegate.state or capture!
        if (q_to_drain) {
            dispatch_sync(q_to_drain, ^{});
        }
        if (old_delegate) {
            old_delegate.state = nullptr;
            old_delegate = nil;
        }
    }
};

// ============================================================================
// DirectShow COM Objects mapped to Guest Virtual Addresses
// ============================================================================
enum class ComKind {
    CreateDevEnum,
    EnumMoniker,
    Moniker,
    PropertyBag,
    SourceFilter,
    StreamConfig,
    GraphBuilder,
    MediaControl,
    MediaEventEx,
    CaptureGraphBuilder2,
    MediaSample,
};

struct GraphState;

struct SourceFilterState {
    CameraInfo camera;
    int width = kDefaultCaptureWidth;
    int height = kDefaultCaptureHeight;
};

struct GraphState {
    std::mutex delivery_mtx; // Serializes DoRenderSample delivery against Stop/StopWhenReady/teardown
    std::shared_ptr<SourceFilterState> src_filter;
    uint32_t src_filter_va = 0;
    uint32_t renderer_ibase_va = 0; // Burnout's CBaseVideoRenderer IBaseFilter* (base + 0x0C)
    uint32_t media_sample_va = 0;
    uint32_t sample_buf_va = 0;
    uint32_t sample_buf_size = 0;
    std::shared_ptr<AVWebcamSession> av_session;
    bool running = false;
    uint64_t frames_delivered = 0;

    ~GraphState() {
        if (av_session) av_session->stop();
        if (sample_buf_va) GuestMemory::instance().heap_free(sample_buf_va);
    }
};

struct ComObj {
    ComKind kind;
    uint32_t guest_va = 0;
    std::atomic<uint32_t> refcount{1};

    // Kind-specific payload
    std::vector<CameraInfo> devices;
    size_t enum_cursor = 0;
    size_t camera_index = 0;
    CameraInfo camera;
    std::shared_ptr<SourceFilterState> src_state;
    std::shared_ptr<GraphState> graph_state;
    std::weak_ptr<GraphState> weak_graph_state; // Used by IMediaSample to prevent reference cycle
    uint32_t graph_va = 0;
};

std::mutex g_com_mtx;
std::unordered_map<uint32_t, std::shared_ptr<ComObj>> g_com_objs;
std::vector<std::weak_ptr<AVWebcamSession>> g_active_sessions;

uint32_t g_vt_create_dev_enum = 0;
uint32_t g_vt_enum_moniker = 0;
uint32_t g_vt_moniker = 0;
uint32_t g_vt_prop_bag = 0;
uint32_t g_vt_source_filter = 0;
uint32_t g_vt_stream_config = 0;
uint32_t g_vt_graph_builder = 0;
uint32_t g_vt_media_control = 0;
uint32_t g_vt_media_event_ex = 0;
uint32_t g_vt_capture_builder = 0;
uint32_t g_vt_media_sample = 0;

std::shared_ptr<ComObj> find_com(uint32_t va) {
    std::lock_guard<std::mutex> lk(g_com_mtx);
    auto it = g_com_objs.find(va);
    return (it != g_com_objs.end()) ? it->second : nullptr;
}

uint32_t alloc_com_obj(ComKind kind, uint32_t vtable_va, std::shared_ptr<ComObj>* out_obj = nullptr) {
    uint32_t va = GuestMemory::instance().heap_alloc(16, true);
    if (!va) return 0;
    mem_w32(va, vtable_va);
    auto obj = std::make_shared<ComObj>();
    obj->kind = kind;
    obj->guest_va = va;
    {
        std::lock_guard<std::mutex> lk(g_com_mtx);
        g_com_objs[va] = obj;
    }
    if (out_obj) *out_obj = obj;
    return va;
}

uint32_t create_vtable(uint32_t num_slots, uint32_t default_stub) {
    uint32_t vt = GuestMemory::instance().heap_alloc(num_slots * 4u, true);
    for (uint32_t i = 0; i < num_slots; ++i) {
        mem_w32(vt + i * 4u, default_stub);
    }
    return vt;
}

void com_addref(X86Context* c) {
    uint32_t self = stack_arg(c, 0);
    auto obj = find_com(self);
    uint32_t r = obj ? ++obj->refcount : 1u;
    ret_stdcall(c, 1, r);
}

void com_release(X86Context* c) {
    uint32_t self = stack_arg(c, 0);
    std::shared_ptr<ComObj> doomed;
    uint32_t r = 0;
    {
        std::lock_guard<std::mutex> lk(g_com_mtx);
        auto it = g_com_objs.find(self);
        if (it != g_com_objs.end()) {
            uint32_t prev = it->second->refcount.fetch_sub(1);
            r = (prev > 0) ? (prev - 1) : 0;
            if (r == 0) {
                doomed = std::move(it->second);
                g_com_objs.erase(it);
            }
        }
    }
    if (doomed) {
        if (doomed->kind == ComKind::GraphBuilder && doomed->graph_state) {
            std::shared_ptr<AVWebcamSession> sess;
            uint32_t sample_va = 0;
            {
                std::lock_guard<std::mutex> dlk(doomed->graph_state->delivery_mtx);
                doomed->graph_state->running = false;
                sess = doomed->graph_state->av_session;
                sample_va = doomed->graph_state->media_sample_va;
                doomed->graph_state->media_sample_va = 0;
            }
            if (sess) sess->stop();
            if (sample_va) {
                {
                    std::lock_guard<std::mutex> lk(g_com_mtx);
                    g_com_objs.erase(sample_va);
                }
                GuestMemory::instance().heap_free(sample_va);
            }
        }
        GuestMemory::instance().heap_free(self);
    }
    ret_stdcall(c, 1, r);
}

void com_qi_simple(X86Context* c) {
    uint32_t self = stack_arg(c, 0);
    uint32_t riid = stack_arg(c, 1);
    uint32_t ppv = stack_arg(c, 2);
    if (!ppv) { ret_stdcall(c, 3, kE_POINTER); return; }
    mem_w32(ppv, 0);
    auto obj = find_com(self);
    if (!obj || !riid) { ret_stdcall(c, 3, kE_NOINTERFACE); return; }

    bool match = guid_eq_va(riid, kIID_IUnknown);
    switch (obj->kind) {
        case ComKind::CreateDevEnum: match = match || guid_eq_va(riid, kIID_ICreateDevEnum); break;
        case ComKind::SourceFilter:  match = match || guid_eq_va(riid, kIID_IBaseFilter); break;
        case ComKind::StreamConfig:  match = match || guid_eq_va(riid, kIID_IAMStreamConfig); break;
        case ComKind::PropertyBag:   match = match || guid_eq_va(riid, kIID_IPropertyBag); break;
        case ComKind::CaptureGraphBuilder2: match = match || guid_eq_va(riid, kIID_ICaptureGraphBuilder2); break;
        case ComKind::MediaControl:  match = match || guid_eq_va(riid, kIID_IMediaControl); break;
        case ComKind::MediaEventEx:  match = match || guid_eq_va(riid, kIID_IMediaEventEx); break;
        default: break;
    }
    if (match) {
        obj->refcount++;
        mem_w32(ppv, self);
        ret_stdcall(c, 3, kS_OK);
        return;
    }
    ret_stdcall(c, 3, kE_NOINTERFACE);
}

std::once_flag g_vtables_once;

void init_vtables() {
    std::call_once(g_vtables_once, []() {
    auto& d = Dispatch::instance();

    uint32_t th_addref = d.register_com_thunk("DS::AddRef", com_addref);
    uint32_t th_release = d.register_com_thunk("DS::Release", com_release);
    uint32_t th_qi = d.register_com_thunk("DS::QI", com_qi_simple);
    uint32_t th_ok[8] = {};
    uint32_t th_notimpl[8] = {};
    for (uint32_t na = 1; na <= 7; ++na) {
        th_ok[na] = d.register_com_thunk("DS::StubOK_" + std::to_string(na), [na](X86Context* c) { ret_stdcall(c, na, kS_OK); });
        th_notimpl[na] = d.register_com_thunk("DS::NotImpl_" + std::to_string(na), [na](X86Context* c) { ret_stdcall(c, na, 0x80004001u); });
    }
    auto set_arities = [&](uint32_t vt, std::initializer_list<uint32_t> arities, bool ok_default = false) {
        uint32_t idx = 0;
        for (uint32_t na : arities) {
            mem_w32(vt + idx * 4u, ok_default ? th_ok[na] : th_notimpl[na]);
            ++idx;
        }
    };

    // ---- ICreateDevEnum ----
    g_vt_create_dev_enum = create_vtable(4, th_ok[1]);
    set_arities(g_vt_create_dev_enum, {3, 1, 1, 4}, true);
    mem_w32(g_vt_create_dev_enum + 0x00, th_qi);
    mem_w32(g_vt_create_dev_enum + 0x04, th_addref);
    mem_w32(g_vt_create_dev_enum + 0x08, th_release);
    mem_w32(g_vt_create_dev_enum + 0x0C, d.register_com_thunk("ICreateDevEnum::CreateClassEnumerator", [](X86Context* c) {
        uint32_t clsid_va = stack_arg(c, 1);
        uint32_t out_enum_va = stack_arg(c, 2);
        if (!out_enum_va) { ret_stdcall(c, 4, kE_POINTER); return; }
        mem_w32(out_enum_va, 0);

        if (!guid_eq_va(clsid_va, kCLSID_VideoInputDeviceCategory)) {
            ret_stdcall(c, 4, kS_FALSE);
            return;
        }

        auto cams = get_boot_or_fresh_cameras();
        std::fprintf(stderr, "[WEBCAM] CreateClassEnumerator(VideoInputDevice): found %zu macOS camera(s)\n", cams.size());
        for (size_t i = 0; i < cams.size(); ++i) {
            std::fprintf(stderr, "  [%zu] '%s' (uid='%s'%s)\n",
                         i, cams[i].friendly_name.c_str(), cams[i].unique_id.c_str(),
                         cams[i].is_default ? ", default" : "");
        }
        if (cams.empty()) {
            ret_stdcall(c, 4, kS_FALSE);
            return;
        }

        std::shared_ptr<ComObj> enum_obj;
        uint32_t va = alloc_com_obj(ComKind::EnumMoniker, g_vt_enum_moniker, &enum_obj);
        enum_obj->devices = std::move(cams);
        enum_obj->enum_cursor = 0;
        mem_w32(out_enum_va, va);
        ret_stdcall(c, 4, kS_OK);
    }));

    // ---- IEnumMoniker ----
    g_vt_enum_moniker = create_vtable(7, th_ok[1]);
    set_arities(g_vt_enum_moniker, {3, 1, 1, 4, 2, 1, 2}, false);
    mem_w32(g_vt_enum_moniker + 0x00, th_qi);
    mem_w32(g_vt_enum_moniker + 0x04, th_addref);
    mem_w32(g_vt_enum_moniker + 0x08, th_release);
    mem_w32(g_vt_enum_moniker + 0x0C, d.register_com_thunk("IEnumMoniker::Next", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t celt = stack_arg(c, 1);
        uint32_t rgelt = stack_arg(c, 2);
        uint32_t pfetched = stack_arg(c, 3);
        auto obj = find_com(self);
        if (!obj || !rgelt) { ret_stdcall(c, 4, kE_POINTER); return; }

        uint32_t fetched = 0;
        while (fetched < celt && obj->enum_cursor < obj->devices.size()) {
            size_t idx = obj->enum_cursor++;
            std::shared_ptr<ComObj> mon;
            uint32_t mon_va = alloc_com_obj(ComKind::Moniker, g_vt_moniker, &mon);
            mon->camera = obj->devices[idx];
            mon->camera_index = idx;
            mon->devices = obj->devices;
            mem_w32(rgelt + fetched * 4u, mon_va);
            fetched++;
        }
        if (pfetched) mem_w32(pfetched, fetched);
        ret_stdcall(c, 4, (fetched == celt) ? kS_OK : kS_FALSE);
    }));
    mem_w32(g_vt_enum_moniker + 0x10, d.register_com_thunk("IEnumMoniker::Skip", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t celt = stack_arg(c, 1);
        auto obj = find_com(self);
        if (obj) obj->enum_cursor = std::min(obj->devices.size(), obj->enum_cursor + celt);
        ret_stdcall(c, 2, kS_OK);
    }));
    mem_w32(g_vt_enum_moniker + 0x14, d.register_com_thunk("IEnumMoniker::Reset", [](X86Context* c) {
        auto obj = find_com(stack_arg(c, 0));
        if (obj) obj->enum_cursor = 0;
        ret_stdcall(c, 1, kS_OK);
    }));

    // ---- IMoniker (IPersistStream + IMoniker = 23 slots) ----
    g_vt_moniker = create_vtable(23, th_notimpl[2]);
    set_arities(g_vt_moniker, {3, 1, 1, 2, 1, 2, 3, 2, 5, 5, 5, 4, 2, 3, 3, 2, 2, 3, 2, 4, 4, 2, 2}, false);
    mem_w32(g_vt_moniker + 0x00, th_qi);
    mem_w32(g_vt_moniker + 0x04, th_addref);
    mem_w32(g_vt_moniker + 0x08, th_release);
    mem_w32(g_vt_moniker + 0x20, d.register_com_thunk("IMoniker::BindToObject", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t ppv = stack_arg(c, 4);
        if (!ppv) { ret_stdcall(c, 5, kE_POINTER); return; }
        mem_w32(ppv, 0);
        auto obj = find_com(self);
        if (!obj) { ret_stdcall(c, 5, kE_FAIL); return; }

        std::shared_ptr<ComObj> flt;
        uint32_t flt_va = alloc_com_obj(ComKind::SourceFilter, g_vt_source_filter, &flt);
        flt->src_state = std::make_shared<SourceFilterState>();
        flt->src_state->camera = obj->camera;
        mem_w32(ppv, flt_va);
        ret_stdcall(c, 5, kS_OK);
    }));
    mem_w32(g_vt_moniker + 0x24, d.register_com_thunk("IMoniker::BindToStorage", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t ppv = stack_arg(c, 4);
        if (!ppv) { ret_stdcall(c, 5, kE_POINTER); return; }
        mem_w32(ppv, 0);
        auto obj = find_com(self);
        if (!obj) { ret_stdcall(c, 5, kE_FAIL); return; }

        std::shared_ptr<ComObj> bag;
        uint32_t bag_va = alloc_com_obj(ComKind::PropertyBag, g_vt_prop_bag, &bag);
        bag->camera = obj->camera;
        bag->camera_index = obj->camera_index;
        bag->devices = obj->devices;
        mem_w32(ppv, bag_va);
        ret_stdcall(c, 5, kS_OK);
    }));

    // ---- IPropertyBag ----
    g_vt_prop_bag = create_vtable(5, th_ok[1]);
    set_arities(g_vt_prop_bag, {3, 1, 1, 4, 3}, false);
    mem_w32(g_vt_prop_bag + 0x00, th_qi);
    mem_w32(g_vt_prop_bag + 0x04, th_addref);
    mem_w32(g_vt_prop_bag + 0x08, th_release);
    mem_w32(g_vt_prop_bag + 0x0C, d.register_com_thunk("IPropertyBag::Read", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t prop_va = stack_arg(c, 1);
        uint32_t var_va = stack_arg(c, 2);
        auto obj = find_com(self);
        if (!obj || !prop_va || !var_va) { ret_stdcall(c, 4, kE_INVALIDARG); return; }

        std::string prop = to_lower_ascii(read_guest_wstr_utf8(prop_va));
        std::string val;

        if (prop == "devicepath") {
            resolve_webcam_pe_addrs();
            // Burnout compares DevicePath case-insensitively against [Settings] Webcam.
            // Since macOS has no BurnoutConfigTool.exe, if Webcam is empty/auto or doesn't match
            // any connected camera, match the system's default macOS camera (index 0) automatically.
            std::string cfg = g_bp_config_webcam_path_va ? read_guest_cstr(g_bp_config_webcam_path_va) : std::string();
            std::string cfg_l = to_lower_ascii(cfg);

            if (cfg_l == "none" || cfg_l == "off" || cfg_l == "disabled") {
                val = obj->camera.unique_id; // Never matches "none"/"off"/"disabled"
            } else {
                bool any_exact = false;
                for (const auto& cam : obj->devices) {
                    if (to_lower_ascii(cam.unique_id) == cfg_l ||
                        to_lower_ascii(cam.friendly_name) == cfg_l) {
                        any_exact = true;
                        break;
                    }
                }
                if (any_exact) {
                    if (to_lower_ascii(obj->camera.unique_id) == cfg_l ||
                        to_lower_ascii(obj->camera.friendly_name) == cfg_l) {
                        val = cfg;
                    } else {
                        val = obj->camera.unique_id;
                    }
                } else if (obj->camera_index == 0) {
                    // Auto-select default macOS camera when config Webcam is empty/unset/stale
                    val = cfg;
                } else {
                    val = obj->camera.unique_id;
                }
            }
        } else if (prop == "friendlyname" || prop == "description") {
            val = obj->camera.friendly_name;
        } else {
            ret_stdcall(c, 4, kE_INVALIDARG);
            return;
        }

        uint32_t bstr = alloc_guest_bstr(val);
        std::memset(g_mem + var_va, 0, 16);
        mem_w16(var_va + 0, 8u); // VT_BSTR
        mem_w32(var_va + 8, bstr);
        ret_stdcall(c, 4, kS_OK);
    }));

    // ---- IBaseFilter (Video Capture Source: IPersist + IMediaFilter + IBaseFilter = 14 slots) ----
    g_vt_source_filter = create_vtable(16, th_ok[1]);
    set_arities(g_vt_source_filter, {3, 1, 1, 2, 1, 1, 3, 3, 2, 2, 2, 3, 2, 3, 2, 1}, true);
    mem_w32(g_vt_source_filter + 0x00, th_qi);
    mem_w32(g_vt_source_filter + 0x04, th_addref);
    mem_w32(g_vt_source_filter + 0x08, th_release);

    // ---- IAMStreamConfig ----
    g_vt_stream_config = create_vtable(7, th_ok[1]);
    set_arities(g_vt_stream_config, {3, 1, 1, 2, 2, 3, 4}, true);
    mem_w32(g_vt_stream_config + 0x00, th_qi);
    mem_w32(g_vt_stream_config + 0x04, th_addref);
    mem_w32(g_vt_stream_config + 0x08, th_release);
    mem_w32(g_vt_stream_config + 0x0C, d.register_com_thunk("IAMStreamConfig::SetFormat", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t pmt = stack_arg(c, 1);
        auto obj = find_com(self);
        if (!obj || !pmt) { ret_stdcall(c, 2, kE_INVALIDARG); return; }
        uint32_t vih = mem_r32(pmt + 0x44);
        if (vih && obj->src_state) {
            int32_t w = static_cast<int32_t>(mem_r32(vih + 0x34));
            int32_t h = std::abs(static_cast<int32_t>(mem_r32(vih + 0x38)));
            if (w >= 64 && w <= 1920 && h >= 64 && h <= 1080) {
                obj->src_state->width = w;
                obj->src_state->height = h;
            }
        }
        ret_stdcall(c, 2, kS_OK);
    }));
    mem_w32(g_vt_stream_config + 0x10, d.register_com_thunk("IAMStreamConfig::GetFormat", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t ppmt = stack_arg(c, 1);
        auto obj = find_com(self);
        if (!obj || !ppmt) { ret_stdcall(c, 2, kE_POINTER); return; }
        int w = obj->src_state ? obj->src_state->width : kDefaultCaptureWidth;
        int h = obj->src_state ? obj->src_state->height : kDefaultCaptureHeight;
        mem_w32(ppmt, alloc_rgb24_media_type(w, h));
        ret_stdcall(c, 2, kS_OK);
    }));
    mem_w32(g_vt_stream_config + 0x14, d.register_com_thunk("IAMStreamConfig::GetNumberOfCapabilities", [](X86Context* c) {
        uint32_t pcount = stack_arg(c, 1);
        uint32_t psize = stack_arg(c, 2);
        if (!pcount || !psize) { ret_stdcall(c, 3, kE_POINTER); return; }
        mem_w32(pcount, 1u);   // Advertise crisp 320x240 RGB24 (score 18; Burnout natively 2x2 downsamples to 160x120)
        mem_w32(psize, 0x80u); // sizeof(VIDEO_STREAM_CONFIG_CAPS) == 128 (asserted by Burnout!)
        ret_stdcall(c, 3, kS_OK);
    }));
    mem_w32(g_vt_stream_config + 0x18, d.register_com_thunk("IAMStreamConfig::GetStreamCaps", [](X86Context* c) {
        uint32_t idx = stack_arg(c, 1);
        uint32_t ppmt = stack_arg(c, 2);
        uint32_t pscc = stack_arg(c, 3);
        if (!ppmt || !pscc) { ret_stdcall(c, 4, kE_POINTER); return; }
        if (idx != 0) { ret_stdcall(c, 4, kS_FALSE); return; }

        uint32_t pmt = alloc_rgb24_media_type(kDefaultCaptureWidth, kDefaultCaptureHeight);
        mem_w32(ppmt, pmt);

        // Fill VIDEO_STREAM_CONFIG_CAPS (0x80 bytes)
        std::memset(g_mem + pscc, 0, 0x80);
        std::memcpy(g_mem + pscc + 0x00, kFORMAT_VideoInfo, 16);
        mem_w32(pscc + 0x14, static_cast<uint32_t>(kDefaultCaptureWidth));  // InputSize.cx
        mem_w32(pscc + 0x18, static_cast<uint32_t>(kDefaultCaptureHeight)); // InputSize.cy
        mem_w32(pscc + 0x3C, static_cast<uint32_t>(kDefaultCaptureWidth));  // MinOutputSize.cx
        mem_w32(pscc + 0x40, static_cast<uint32_t>(kDefaultCaptureHeight)); // MinOutputSize.cy
        mem_w32(pscc + 0x44, static_cast<uint32_t>(kDefaultCaptureWidth));  // MaxOutputSize.cx
        mem_w32(pscc + 0x48, static_cast<uint32_t>(kDefaultCaptureHeight)); // MaxOutputSize.cy
        ret_stdcall(c, 4, kS_OK);
    }));

    // ---- IMediaSample (21 slots: slot 11/0x2C = GetActualDataLength(1), slot 12/0x30 = SetActualDataLength(2)) ----
    g_vt_media_sample = create_vtable(21, th_ok[1]);
    set_arities(g_vt_media_sample, {3, 1, 1, 2, 1, 3, 3, 1, 2, 1, 2, 1, 2, 2, 2, 1, 2, 3, 3, 1, 2}, true);
    mem_w32(g_vt_media_sample + 0x00, th_qi);
    mem_w32(g_vt_media_sample + 0x04, th_addref);
    mem_w32(g_vt_media_sample + 0x08, th_release);
    mem_w32(g_vt_media_sample + 0x0C, d.register_com_thunk("IMediaSample::GetPointer", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t ppbuf = stack_arg(c, 1);
        auto obj = find_com(self);
        auto gs = obj ? obj->weak_graph_state.lock() : nullptr;
        if (!ppbuf || !gs || !gs->sample_buf_va) {
            ret_stdcall(c, 2, kE_FAIL);
            return;
        }
        mem_w32(ppbuf, gs->sample_buf_va);
        ret_stdcall(c, 2, kS_OK);
    }));
    mem_w32(g_vt_media_sample + 0x10, d.register_com_thunk("IMediaSample::GetSize", [](X86Context* c) {
        auto obj = find_com(stack_arg(c, 0));
        auto gs = obj ? obj->weak_graph_state.lock() : nullptr;
        uint32_t sz = gs ? gs->sample_buf_size : 0u;
        ret_stdcall(c, 1, sz);
    }));
    mem_w32(g_vt_media_sample + 0x2C, d.register_com_thunk("IMediaSample::GetActualDataLength", [](X86Context* c) {
        auto obj = find_com(stack_arg(c, 0));
        auto gs = obj ? obj->weak_graph_state.lock() : nullptr;
        uint32_t sz = gs ? gs->sample_buf_size : 0u;
        ret_stdcall(c, 1, sz);
    }));

    // ---- IGraphBuilder (IFilterGraph + IGraphBuilder = 16 slots) ----
    g_vt_graph_builder = create_vtable(20, th_ok[1]);
    set_arities(g_vt_graph_builder, {3, 1, 1, 3, 2, 2, 3, 4, 2, 2, 1, 2, 3, 2, 3, 2, 2, 1, 1, 1}, true);
    mem_w32(g_vt_graph_builder + 0x00, d.register_com_thunk("IGraphBuilder::QI", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t riid = stack_arg(c, 1);
        uint32_t ppv = stack_arg(c, 2);
        if (!ppv) { ret_stdcall(c, 3, kE_POINTER); return; }
        mem_w32(ppv, 0);
        auto obj = find_com(self);
        if (!obj || !riid) { ret_stdcall(c, 3, kE_NOINTERFACE); return; }

        if (guid_eq_va(riid, kIID_IUnknown) || guid_eq_va(riid, kIID_IGraphBuilder) || guid_eq_va(riid, kIID_IFilterGraph)) {
            obj->refcount++;
            mem_w32(ppv, self);
            ret_stdcall(c, 3, kS_OK);
            return;
        }
        if (guid_eq_va(riid, kIID_IMediaControl)) {
            std::shared_ptr<ComObj> mc;
            uint32_t mc_va = alloc_com_obj(ComKind::MediaControl, g_vt_media_control, &mc);
            mc->graph_state = obj->graph_state;
            mem_w32(ppv, mc_va);
            ret_stdcall(c, 3, kS_OK);
            return;
        }
        if (guid_eq_va(riid, kIID_IMediaEventEx)) {
            std::shared_ptr<ComObj> me;
            uint32_t me_va = alloc_com_obj(ComKind::MediaEventEx, g_vt_media_event_ex, &me);
            me->graph_state = obj->graph_state;
            mem_w32(ppv, me_va);
            ret_stdcall(c, 3, kS_OK);
            return;
        }
        ret_stdcall(c, 3, kE_NOINTERFACE);
    }));
    mem_w32(g_vt_graph_builder + 0x04, th_addref);
    mem_w32(g_vt_graph_builder + 0x08, th_release);
    mem_w32(g_vt_graph_builder + 0x0C, d.register_com_thunk("IGraphBuilder::AddFilter", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t pfilter = stack_arg(c, 1);
        uint32_t pname = stack_arg(c, 2);
        auto obj = find_com(self);
        if (obj && obj->graph_state && pfilter) {
            std::string name = pname ? to_lower_ascii(read_guest_wstr_utf8(pname)) : "";
            if (name == "texturerenderer") {
                obj->graph_state->renderer_ibase_va = pfilter;
            } else {
                auto src = find_com(pfilter);
                if (src && src->kind == ComKind::SourceFilter) {
                    obj->graph_state->src_filter = src->src_state;
                    obj->graph_state->src_filter_va = pfilter;
                }
            }
        }
        ret_stdcall(c, 3, kS_OK);
    }));

    // ---- IMediaControl (IDispatch + IMediaControl = 16 slots) ----
    g_vt_media_control = create_vtable(16, th_ok[1]);
    set_arities(g_vt_media_control, {3, 1, 1, 2, 4, 6, 7, 1, 1, 1, 3, 2, 3, 2, 2, 1}, true);
    mem_w32(g_vt_media_control + 0x00, th_qi);
    mem_w32(g_vt_media_control + 0x04, th_addref);
    mem_w32(g_vt_media_control + 0x08, th_release);
    mem_w32(g_vt_media_control + 0x1C, d.register_com_thunk("IMediaControl::Run", [](X86Context* c) {
        auto obj = find_com(stack_arg(c, 0));
        if (!obj || !obj->graph_state) { ret_stdcall(c, 1, kE_FAIL); return; }
        auto& gs = *obj->graph_state;
        std::shared_ptr<AVWebcamSession> sess;
        std::shared_ptr<AVWebcamSession> old_sess;
        {
            std::lock_guard<std::mutex> dlk(gs.delivery_mtx);
            std::string want_uid = gs.src_filter ? gs.src_filter->camera.unique_id : "";
            int want_w = gs.src_filter ? gs.src_filter->width : kDefaultCaptureWidth;
            int want_h = gs.src_filter ? gs.src_filter->height : kDefaultCaptureHeight;
            if (gs.av_session && gs.av_session->device_uid != want_uid) {
                old_sess = std::move(gs.av_session);
            }
            if (!gs.av_session) {
                gs.av_session = std::make_shared<AVWebcamSession>();
                gs.av_session->device_uid = want_uid;
                if (gs.src_filter) gs.av_session->friendly_name = gs.src_filter->camera.friendly_name;
                std::lock_guard<std::mutex> lk(g_com_mtx);
                g_active_sessions.push_back(gs.av_session);
            }
            {
                std::lock_guard<std::mutex> clk(gs.av_session->capture.mtx);
                gs.av_session->capture.width = want_w;
                gs.av_session->capture.height = want_h;
            }
            gs.running = true;
            sess = gs.av_session;
        }
        if (old_sess) old_sess->stop();
        if (sess) sess->start();
        ret_stdcall(c, 1, kS_OK);
    }));
    auto stop_handler = [](X86Context* c) {
        auto obj = find_com(stack_arg(c, 0));
        if (obj && obj->graph_state) {
            std::shared_ptr<AVWebcamSession> sess;
            {
                // Waits for any in-flight DoRenderSample on PCBackgroundCameraThread to finish
                // before Stop/StopWhenReady returns and Burnout destroys CBaseVideoRenderer!
                std::lock_guard<std::mutex> dlk(obj->graph_state->delivery_mtx);
                obj->graph_state->running = false;
                sess = obj->graph_state->av_session;
            }
            if (sess) sess->stop();
        }
        ret_stdcall(c, 1, kS_OK);
    };
    mem_w32(g_vt_media_control + 0x20, d.register_com_thunk("IMediaControl::Pause", stop_handler));
    mem_w32(g_vt_media_control + 0x24, d.register_com_thunk("IMediaControl::Stop", stop_handler));
    mem_w32(g_vt_media_control + 0x28, d.register_com_thunk("IMediaControl::GetState", [](X86Context* c) {
        auto obj = find_com(stack_arg(c, 0));
        uint32_t pfs = stack_arg(c, 2);
        bool is_run = false;
        if (obj && obj->graph_state) {
            std::lock_guard<std::mutex> dlk(obj->graph_state->delivery_mtx);
            is_run = obj->graph_state->running;
        }
        if (pfs) mem_w32(pfs, is_run ? 2u : 0u);
        ret_stdcall(c, 3, kS_OK);
    }));
    mem_w32(g_vt_media_control + 0x3C, d.register_com_thunk("IMediaControl::StopWhenReady", stop_handler));

    // ---- IMediaEventEx (IDispatch + IMediaEvent + IMediaEventEx = 16 slots) ----
    g_vt_media_event_ex = create_vtable(16, th_ok[1]);
    set_arities(g_vt_media_event_ex, {3, 1, 1, 2, 4, 6, 7, 2, 5, 3, 2, 2, 4, 4, 2, 2}, true);
    mem_w32(g_vt_media_event_ex + 0x00, th_qi);
    mem_w32(g_vt_media_event_ex + 0x04, th_addref);
    mem_w32(g_vt_media_event_ex + 0x08, th_release);
    mem_w32(g_vt_media_event_ex + 0x20, d.register_com_thunk("IMediaEventEx::GetEvent", [](X86Context* c) {
        // Burnout's PCBackgroundCameraThread calls GetEvent() every ~15ms while running.
        // Deliver any newly captured AVFoundation frame into Burnout's CBaseVideoRenderer::DoRenderSample
        // directly on this guest thread (which already has a valid X86Context, stack, and TEB!).
        auto obj = find_com(stack_arg(c, 0));
        if (obj && obj->graph_state) {
            auto& gs = *obj->graph_state;
            std::lock_guard<std::mutex> dlk(gs.delivery_mtx);
            if (gs.running && gs.av_session && gs.renderer_ibase_va >= 0x10u && gs.media_sample_va && gs.sample_buf_va) {
                auto& cap = gs.av_session->capture;
                bool has_new_frame = false;
                {
                    std::lock_guard<std::mutex> lk(cap.mtx);
                    if (cap.produced_seq != cap.delivered_seq &&
                        !cap.bgr24_bottom_up.empty() &&
                        cap.bgr24_bottom_up.size() <= gs.sample_buf_size) {
                        std::memcpy(g_mem + gs.sample_buf_va, cap.bgr24_bottom_up.data(), cap.bgr24_bottom_up.size());
                        cap.delivered_seq = cap.produced_seq;
                        has_new_frame = true;
                    }
                }
                if (has_new_frame) {
                    resolve_webcam_pe_addrs();
                    uint32_t renderer_base = gs.renderer_ibase_va - 0x0Cu;
                    if (g_bp_renderer_vtable_va != 0u && g_bp_renderer_do_sample_va != 0u &&
                        mem_r32(renderer_base) == g_bp_renderer_vtable_va) {
                        call_guest_thiscall_1(c, g_bp_renderer_do_sample_va, renderer_base, gs.media_sample_va);
                        gs.frames_delivered++;
                        if (gs.frames_delivered == 1) {
                            std::fprintf(stderr, "[WEBCAM] First live camera frame delivered to Burnout renderer!\n");
                        }
                    }
                }
            }
        }
        ret_stdcall(c, 5, kE_ABORT); // No DirectShow graph events pending
    }));
    mem_w32(g_vt_media_event_ex + 0x30, d.register_com_thunk("IMediaEventEx::FreeEventParams", [](X86Context* c) {
        ret_stdcall(c, 4, kS_OK);
    }));

    // ---- ICaptureGraphBuilder2 (12 slots) ----
    g_vt_capture_builder = create_vtable(12, th_ok[1]);
    set_arities(g_vt_capture_builder, {3, 1, 1, 2, 2, 5, 6, 6, 7, 5, 5, 5}, true);
    mem_w32(g_vt_capture_builder + 0x00, th_qi);
    mem_w32(g_vt_capture_builder + 0x04, th_addref);
    mem_w32(g_vt_capture_builder + 0x08, th_release);
    mem_w32(g_vt_capture_builder + 0x0C, d.register_com_thunk("ICaptureGraphBuilder2::SetFiltergraph", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t pfg = stack_arg(c, 1);
        auto obj = find_com(self);
        auto fg = find_com(pfg);
        if (obj && fg) {
            obj->graph_va = pfg;
            obj->graph_state = fg->graph_state;
        }
        ret_stdcall(c, 2, kS_OK);
    }));
    mem_w32(g_vt_capture_builder + 0x10, d.register_com_thunk("ICaptureGraphBuilder2::GetFiltergraph", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t ppfg = stack_arg(c, 1);
        auto obj = find_com(self);
        if (!ppfg) { ret_stdcall(c, 2, kE_POINTER); return; }
        mem_w32(ppfg, obj ? obj->graph_va : 0u);
        if (obj && obj->graph_va) {
            auto fg = find_com(obj->graph_va);
            if (fg) fg->refcount++;
        }
        ret_stdcall(c, 2, kS_OK);
    }));
    mem_w32(g_vt_capture_builder + 0x18, d.register_com_thunk("ICaptureGraphBuilder2::FindInterface", [](X86Context* c) {
        uint32_t pf = stack_arg(c, 3);
        uint32_t riid = stack_arg(c, 4);
        uint32_t ppint = stack_arg(c, 5);
        if (!ppint) { ret_stdcall(c, 6, kE_POINTER); return; }
        mem_w32(ppint, 0);

        auto src = find_com(pf);
        if (!src || src->kind != ComKind::SourceFilter || !guid_eq_va(riid, kIID_IAMStreamConfig)) {
            ret_stdcall(c, 6, kE_NOINTERFACE);
            return;
        }
        std::shared_ptr<ComObj> cfg;
        uint32_t cfg_va = alloc_com_obj(ComKind::StreamConfig, g_vt_stream_config, &cfg);
        cfg->src_state = src->src_state;
        mem_w32(ppint, cfg_va);
        ret_stdcall(c, 6, kS_OK);
    }));
    mem_w32(g_vt_capture_builder + 0x1C, d.register_com_thunk("ICaptureGraphBuilder2::RenderStream", [](X86Context* c) {
        uint32_t self = stack_arg(c, 0);
        uint32_t psource = stack_arg(c, 3);
        uint32_t prenderer = stack_arg(c, 5);
        auto obj = find_com(self);
        if (!obj || !obj->graph_state || !prenderer) {
            ret_stdcall(c, 6, kE_FAIL);
            return;
        }
        auto& gs = *obj->graph_state;
        int w = kDefaultCaptureWidth;
        int h = kDefaultCaptureHeight;
        {
            std::lock_guard<std::mutex> dlk(gs.delivery_mtx);
            gs.renderer_ibase_va = prenderer;

            auto src = find_com(psource);
            if (src && src->src_state) {
                gs.src_filter = src->src_state;
                gs.src_filter_va = psource;
            }
            w = gs.src_filter ? gs.src_filter->width : kDefaultCaptureWidth;
            h = gs.src_filter ? gs.src_filter->height : kDefaultCaptureHeight;

            // Allocate guest IMediaSample + pixel staging buffer for BGR24 delivery under delivery_mtx
            uint32_t stride = static_cast<uint32_t>(((w * 3) + 3) & ~3);
            uint32_t buf_sz = stride * static_cast<uint32_t>(h);
            if (gs.sample_buf_va) GuestMemory::instance().heap_free(gs.sample_buf_va);
            gs.sample_buf_va = GuestMemory::instance().heap_alloc(buf_sz, true);
            gs.sample_buf_size = buf_sz;
            if (!gs.media_sample_va) {
                std::shared_ptr<ComObj> sample;
                gs.media_sample_va = alloc_com_obj(ComKind::MediaSample, g_vt_media_sample, &sample);
                sample->weak_graph_state = obj->graph_state;
            }
        }

        // Configure Burnout's internal CBaseVideoRenderer directly via CheckMediaType + SetMediaType
        resolve_webcam_pe_addrs();
        uint32_t renderer_base = prenderer - 0x0Cu;
        if (prenderer >= 0x10u && g_bp_renderer_vtable_va != 0u &&
            g_bp_renderer_check_mt_va != 0u && g_bp_renderer_set_mt_va != 0u &&
            mem_r32(renderer_base) == g_bp_renderer_vtable_va) {
            uint32_t pmt = alloc_rgb24_media_type(w, h);
            uint32_t hr_check = call_guest_thiscall_1(c, g_bp_renderer_check_mt_va, renderer_base, pmt);
            uint32_t hr_set = (hr_check == kS_OK)
                ? call_guest_thiscall_1(c, g_bp_renderer_set_mt_va, renderer_base, pmt)
                : hr_check;
            free_media_type(pmt);
            std::fprintf(stderr, "[WEBCAM] RenderStream configured Burnout CBaseVideoRenderer (%dx%d RGB24): CheckMT=0x%X SetMT=0x%X\n",
                         w, h, hr_check, hr_set);
            if (static_cast<int32_t>(hr_set) < 0) {
                ret_stdcall(c, 6, hr_set);
                return;
            }
        }
        ret_stdcall(c, 6, kS_OK);
    }));
    });
}

}  // namespace

bool try_co_create_webcam_instance(const uint8_t clsid[16],
                                   const uint8_t iid[16],
                                   uint32_t* out_va,
                                   uint32_t* out_hr) {
    if (!clsid || !iid || !out_va || !out_hr) return false;

    if (guid_eq(clsid, kCLSID_FilterGraph)) {
        init_vtables();
        if (!guid_eq(iid, kIID_IGraphBuilder) && !guid_eq(iid, kIID_IFilterGraph) && !guid_eq(iid, kIID_IUnknown)) {
            *out_va = 0;
            *out_hr = kE_NOINTERFACE;
            return true;
        }
        std::shared_ptr<ComObj> fg;
        uint32_t va = alloc_com_obj(ComKind::GraphBuilder, g_vt_graph_builder, &fg);
        fg->graph_state = std::make_shared<GraphState>();
        *out_va = va;
        *out_hr = va ? kS_OK : kE_FAIL;
        return true;
    }

    if (guid_eq(clsid, kCLSID_CaptureGraphBuilder2)) {
        init_vtables();
        if (!guid_eq(iid, kIID_ICaptureGraphBuilder2) && !guid_eq(iid, kIID_IUnknown)) {
            *out_va = 0;
            *out_hr = kE_NOINTERFACE;
            return true;
        }
        uint32_t va = alloc_com_obj(ComKind::CaptureGraphBuilder2, g_vt_capture_builder);
        *out_va = va;
        *out_hr = va ? kS_OK : kE_FAIL;
        return true;
    }

    if (guid_eq(clsid, kCLSID_SystemDeviceEnum)) {
        init_vtables();
        if (!guid_eq(iid, kIID_ICreateDevEnum) && !guid_eq(iid, kIID_IUnknown)) {
            *out_va = 0;
            *out_hr = kE_NOINTERFACE;
            return true;
        }
        uint32_t va = alloc_com_obj(ComKind::CreateDevEnum, g_vt_create_dev_enum);
        *out_va = va;
        *out_hr = va ? kS_OK : kE_FAIL;
        return true;
    }

    return false;
}

void prewarm_webcam_enumeration() {
    auto& st = g_webcam_prewarm();
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        if (st.started) return;
        st.started = true;
    }
    std::thread([]() {
        auto cams = enumerate_macos_cameras();
        auto& s = g_webcam_prewarm();
        {
            std::lock_guard<std::mutex> lk(s.mtx);
            s.cameras = std::move(cams);
            s.done = true;
        }
        s.cv.notify_all();
    }).detach();
}

void shutdown_webcam() {
    std::vector<std::shared_ptr<AVWebcamSession>> sessions;
    {
        std::lock_guard<std::mutex> lk(g_com_mtx);
        for (auto& wp : g_active_sessions) {
            if (auto sp = wp.lock()) sessions.push_back(std::move(sp));
        }
        g_active_sessions.clear();
    }
    for (auto& s : sessions) s->stop();
}

}  // namespace bp::video
