#pragma once

#include <cstdint>

namespace bp::video {

// Attempts to instantiate a DirectShow webcam COM object for Burnout Paradise
// (CLSID_FilterGraph, CLSID_CaptureGraphBuilder2, CLSID_SystemDeviceEnum).
// Returns true if handled (writes HRESULT to *out_hr and COM pointer to *out_va).
bool try_co_create_webcam_instance(const uint8_t clsid[16],
                                   const uint8_t iid[16],
                                   uint32_t* out_va,
                                   uint32_t* out_hr);

// Pre-warms AVFoundation camera discovery on a background thread at launcher startup
// so Burnout's boot-time CreateClassEnumerator() completes without blocking.
void prewarm_webcam_enumeration();

// Stops any active macOS AVFoundation webcam capture sessions cleanly on exit.
void shutdown_webcam();

}  // namespace bp::video
