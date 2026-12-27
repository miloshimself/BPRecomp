#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>

#include "dispatch.h"
#include "memory.h"
#include "win32_common.h"

#include <mach/mach_time.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bp::win32 {

namespace {

inline bool audio_diag_enabled() {
    static const bool enabled = []() {
        const char* env = std::getenv("BP_AUDIO_DIAG");
        return env && env[0] != '\0' && env[0] != '0';
    }();
    return enabled;
}

constexpr uint32_t DS_OK_VAL              = 0x00000000u;
constexpr uint32_t DSERR_INVALIDPARAM     = 0x80070057u;
constexpr uint32_t DSERR_NOINTERFACE      = 0x80004002u;
constexpr uint32_t DSBCAPS_PRIMARYBUFFER  = 0x00000001u;
constexpr uint32_t DSBPLAY_LOOPING        = 0x00000001u;
constexpr uint32_t DSBSTATUS_PLAYING      = 0x00000001u;
constexpr uint32_t DSBSTATUS_LOOPING      = 0x00000004u;

constexpr uint32_t OUT_SAMPLE_RATE        = 48000u;

constexpr uint8_t kIID_IUnknown[16] = {
    0x00,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46
};
constexpr uint8_t kIID_IDirectSoundBuffer[16] = {
    0xE1,0xA1,0x9A,0x27, 0x81,0x49, 0xCE,0x11, 0xA5,0x21, 0x00,0x20,0xAF,0x0B,0xE5,0x60
};
constexpr uint8_t kIID_IDirectSoundBuffer8[16] = {
    0xFA,0xA4,0x25,0x68, 0x6B,0xBB, 0xD3,0x11, 0x8D,0x2F, 0x00,0xC0,0x4F,0xA3,0x10,0x95
};

struct DSoundBufferObj {
    uint32_t id = 0;
    uint32_t ref_count = 1;
    bool is_primary = false;
    bool is_float = false;
    uint32_t caps_flags = 0;
    uint32_t buffer_bytes = 0;
    uint32_t guest_ring_va = 0;

    uint16_t format_tag = 1; // PCM
    uint16_t channels = 2;
    uint32_t sample_rate = 48000;
    uint16_t bits_per_sample = 16;
    uint16_t block_align = 4;

    // Bit 0 = playing; bits 63..1 = generation counter (bumped on Play/Stop) for CAS-safe RT stop
    std::atomic<uint64_t> play_state{0};
    std::atomic<bool> looping{false};
    std::atomic<double> play_frame{0.0}; // fractional frame position inside ring
    std::atomic<int32_t> volume_mb{0};   // millibels (-10000..0)
    std::atomic<int32_t> pan_mb{0};      // millibels (-10000..10000)
    std::atomic<uint32_t> freq{48000};
    uint64_t last_clock_ns = 0;

    bool is_playing() const {
        return (play_state.load(std::memory_order_acquire) & 1ULL) != 0ULL;
    }
    void set_playing(bool on) {
        uint64_t cur = play_state.load(std::memory_order_relaxed);
        for (;;) {
            uint64_t next = ((cur & ~1ULL) + 2ULL) | (on ? 1ULL : 0ULL);
            if (play_state.compare_exchange_weak(cur, next, std::memory_order_release, std::memory_order_relaxed)) break;
        }
    }

    ~DSoundBufferObj() {
        if (guest_ring_va) {
            GuestMemory::instance().heap_free(guest_ring_va);
            guest_ring_va = 0;
        }
    }

    void parse_waveformat(uint32_t pwfx) {
        if (!pwfx) return;
        format_tag = mem_r16(pwfx + 0);
        channels = std::max<uint16_t>(1, mem_r16(pwfx + 2));
        sample_rate = std::max<uint32_t>(8000, mem_r32(pwfx + 4));
        block_align = std::max<uint16_t>(1, mem_r16(pwfx + 12));
        bits_per_sample = std::max<uint16_t>(8, mem_r16(pwfx + 14));
        uint16_t cb_size = mem_r16(pwfx + 16);
        is_float = (format_tag == 3u);
        if (format_tag == 0xFFFEu && cb_size >= 22u) {
            uint32_t sub_d1 = mem_r32(pwfx + 24); // KSDATAFORMAT_SUBTYPE_PCM=1, IEEE_FLOAT=3
            if (sub_d1 == 3u) is_float = true;
            else if (sub_d1 == 1u) is_float = false;
        }
        freq.store(sample_rate);
    }

    uint32_t current_play_byte() const {
        if (buffer_bytes == 0 || block_align == 0) return 0;
        uint32_t total_frames = buffer_bytes / block_align;
        if (total_frames == 0) return 0;
        uint32_t f = static_cast<uint32_t>(std::fmod(play_frame.load(std::memory_order_acquire), static_cast<double>(total_frames)));
        return (f * block_align) % buffer_bytes;
    }
};

struct CoreAudioDSound {
    std::mutex mtx;
    std::mutex list_mtx; // Protects active_list only (never held by Lock/Play/GetCurrentPosition!)
    std::mutex audio_init_mtx;
    uint32_t vt_ds8 = 0;
    uint32_t vt_buf = 0;
    uint32_t ds8_va = 0;
    uint32_t next_id = 1;
    uint32_t speaker_config = 2; // DSSPEAKER_STEREO

    std::unordered_map<uint32_t, std::shared_ptr<DSoundBufferObj>> buffers;
    // Snapshot list accessed by real-time CoreAudio render callback under list_mtx (zero RT allocs/dropouts)
    std::vector<std::shared_ptr<DSoundBufferObj>> active_list;

    AudioComponentInstance audio_unit = nullptr;
    std::atomic<bool> audio_running{false};
    std::atomic<bool> shutting_down{false};
    std::atomic<bool> restart_pending{false};
    bool device_listener_installed = false;
    std::atomic<uint32_t> last_cb_frames{512u};
    float focus_gain = 1.0f;
    mach_timebase_info_data_t tb{};

    // Lock-free diagnostic telemetry counters (updated on RT thread, logged off-RT when BP_AUDIO_DIAG=1)
    std::atomic<uint64_t> diag_cb_count{0};
    std::atomic<uint64_t> diag_frames{0};
    std::atomic<uint64_t> diag_nans{0};
    std::atomic<uint64_t> diag_clips{0};
    std::atomic<uint32_t> diag_peak_x1000{0};
    std::atomic<uint64_t> diag_last_log_ns{0};

    uint32_t safe_write_cursor_byte(const std::shared_ptr<DSoundBufferObj>& b) const {
        if (!b || b->buffer_bytes == 0 || b->block_align == 0) return 0;
        uint32_t total_frames = b->buffer_bytes / b->block_align;
        if (total_frames == 0) return 0;
        uint32_t pb = b->current_play_byte();
        uint32_t cb_f = std::max(256u, last_cb_frames.load(std::memory_order_relaxed));
        double rate_scale = static_cast<double>(b->freq.load(std::memory_order_relaxed)) / static_cast<double>(OUT_SAMPLE_RATE);
        if (rate_scale < 0.25) rate_scale = 0.25;
        uint32_t lead_frames = static_cast<uint32_t>(std::ceil(static_cast<double>(cb_f * 2u) * rate_scale));
        lead_frames = std::clamp(lead_frames, 1u, std::max(1u, total_frames / 4u));
        uint32_t lead_bytes = lead_frames * b->block_align;
        return (pb + lead_bytes) % b->buffer_bytes;
    }

    uint64_t now_ns() {
        if (tb.denom == 0) mach_timebase_info(&tb);
        return (mach_absolute_time() * tb.numer) / tb.denom;
    }

    static OSStatus render_callback(void* inRefCon,
                                    AudioUnitRenderActionFlags* /*ioActionFlags*/,
                                    const AudioTimeStamp* /*inTimeStamp*/,
                                    UInt32 /*inBusNumber*/,
                                    UInt32 inNumberFrames,
                                    AudioBufferList* ioData) {
        auto* self = static_cast<CoreAudioDSound*>(inRefCon);
        static thread_local bool s_named = false;
        if (!s_named) { s_named = true; register_current_thread_label("CoreAudio_Mix"); }
        if (!ioData || ioData->mNumberBuffers == 0) return noErr;
        float* out = static_cast<float*>(ioData->mBuffers[0].mData);
        if (!out) return noErr;
        if (inNumberFrames > 0) self->last_cb_frames.store(inNumberFrames, std::memory_order_relaxed);
        std::memset(out, 0, inNumberFrames * 2u * sizeof(float));

        // Lock list_mtx directly: it is ONLY ever taken on buffer create/destroy (never during
        // GetCurrentPosition/Lock/Play/SetVolume), eliminating try_lock() silence dropouts and
        // avoiding any std::vector allocation or shared_ptr destruction on the RT audio thread.
        std::lock_guard<std::mutex> llk(self->list_mtx);

        for (const auto& b : self->active_list) {
            if (!b || b->is_primary) continue;
            uint64_t ps0 = b->play_state.load(std::memory_order_acquire);
            if ((ps0 & 1ULL) == 0ULL) continue;
            if (!b->guest_ring_va || b->buffer_bytes == 0 || b->block_align == 0) continue;

            uint32_t total_frames = b->buffer_bytes / b->block_align;
            if (total_frames == 0) continue;

            float gain = 1.0f;
            int32_t vol = b->volume_mb.load(std::memory_order_relaxed);
            if (vol <= -10000) gain = 0.0f;
            else if (vol < 0) gain = std::pow(10.0f, static_cast<float>(vol) / 2000.0f);

            int32_t pan = b->pan_mb.load(std::memory_order_relaxed);
            float lg = gain, rg = gain;
            if (pan > 0) lg *= std::pow(10.0f, -static_cast<float>(pan) / 2000.0f);
            else if (pan < 0) rg *= std::pow(10.0f, static_cast<float>(pan) / 2000.0f);

            double step = static_cast<double>(b->freq.load(std::memory_order_relaxed)) / static_cast<double>(OUT_SAMPLE_RATE);
            if (step <= 0.0) step = 1.0;
            double orig_pos = b->play_frame.load(std::memory_order_acquire);
            double pos = orig_pos;
            bool loop = b->looping.load(std::memory_order_relaxed);
            const uint8_t* ring = g_mem + b->guest_ring_va;
            uint16_t ch = b->channels;
            uint16_t bps = b->bits_per_sample;
            uint16_t ba = b->block_align;
            bool is_flt = b->is_float;
            bool need_interp = (std::fabs(step - 1.0) > 1e-6);
            bool finished_nonloop = false;

            auto read_stereo_frame = [&](uint32_t fidx, float& sl, float& sr) {
                const uint8_t* fp = ring + fidx * ba;
                auto rd_sample = [&](int c) -> float {
                    if (bps == 16) {
                        int16_t s = 0; std::memcpy(&s, fp + c * 2, 2);
                        return static_cast<float>(s) * (1.0f / 32768.0f);
                    } else if (bps == 32 && is_flt) {
                        float f = 0.0f; std::memcpy(&f, fp + c * 4, 4);
                        return f;
                    } else if (bps == 32) {
                        int32_t s = 0; std::memcpy(&s, fp + c * 4, 4);
                        return static_cast<float>(s) * (1.0f / 2147483648.0f);
                    } else if (bps == 8) {
                        return (static_cast<float>(fp[c]) - 128.0f) * (1.0f / 128.0f);
                    }
                    return 0.0f;
                };
                if (ch == 1) {
                    sl = sr = rd_sample(0);
                } else if (ch == 2) {
                    sl = rd_sample(0); sr = rd_sample(1);
                } else if (ch == 4) {
                    // Normalized Quad fold-down (prevents hard clipping)
                    sl = (rd_sample(0) + 0.707f * rd_sample(2)) * 0.586f;
                    sr = (rd_sample(1) + 0.707f * rd_sample(3)) * 0.586f;
                } else if (ch >= 6) {
                    // Normalized 5.1 ITU-R BS.775-1 fold-down -> Stereo
                    float fl = rd_sample(0), fr = rd_sample(1), fc = rd_sample(2),
                          lfe = rd_sample(3), rl = rd_sample(4), rr = rd_sample(5);
                    sl = (fl + 0.707f * fc + 0.5f * lfe + 0.707f * rl) * 0.45f;
                    sr = (fr + 0.707f * fc + 0.5f * lfe + 0.707f * rr) * 0.45f;
                } else {
                    sl = rd_sample(0); sr = rd_sample(1);
                }
            };

            for (UInt32 i = 0; i < inNumberFrames; ++i) {
                uint32_t fi = static_cast<uint32_t>(pos);
                if (fi >= total_frames) {
                    if (loop) {
                        pos = std::fmod(pos, static_cast<double>(total_frames));
                        fi = static_cast<uint32_t>(pos);
                    } else {
                        finished_nonloop = true;
                        pos = 0.0; // Reset to 0 so a subsequent Play() replays cleanly without SetCurrentPosition(0)
                        break;
                    }
                }
                float sl = 0.0f, sr = 0.0f;
                read_stereo_frame(fi, sl, sr);
                if (need_interp) {
                    float frac = static_cast<float>(pos - static_cast<double>(fi));
                    if (frac > 1e-5f) {
                        uint32_t fi1 = fi + 1u;
                        if (fi1 >= total_frames) fi1 = loop ? 0u : fi;
                        float sl1 = 0.0f, sr1 = 0.0f;
                        read_stereo_frame(fi1, sl1, sr1);
                        sl += (sl1 - sl) * frac;
                        sr += (sr1 - sr) * frac;
                    }
                }
                out[i * 2 + 0] += sl * lg;
                out[i * 2 + 1] += sr * rg;
                pos += step;
            }
            if (loop && pos >= static_cast<double>(total_frames)) {
                pos = std::fmod(pos, static_cast<double>(total_frames));
            }
            // Atomic CAS prevents TOCTOU clobbering of concurrent SetCurrentPosition / Play!
            double expected_pos = orig_pos;
            (void)b->play_frame.compare_exchange_strong(expected_pos, pos, std::memory_order_release, std::memory_order_relaxed);
            if (finished_nonloop) {
                uint64_t expected_ps = ps0;
                uint64_t next_ps = (ps0 & ~1ULL) + 2ULL; // playing = 0, bump gen
                (void)b->play_state.compare_exchange_strong(expected_ps, next_ps, std::memory_order_release, std::memory_order_relaxed);
            }
        }

        // Smoothly mute master output when app loses focus (e.g., Mission Control)
        // while keeping all buffer play cursors advancing in exact lockstep with video/game time.
        const float target_gain = is_app_focused() ? 1.0f : 0.0f;
        const float ramp_step = 1.0f / 480.0f; // ~10ms de-click ramp at 48kHz
        float fg = self->focus_gain;
        const bool diag = audio_diag_enabled();
        uint64_t local_nans = 0;
        uint64_t local_clips = 0;
        float local_peak = 0.0f;
        for (UInt32 i = 0; i < inNumberFrames; ++i) {
            if (fg < target_gain) fg = std::min(target_gain, fg + ramp_step);
            else if (fg > target_gain) fg = std::max(target_gain, fg - ramp_step);
            float l = out[i * 2 + 0] * fg;
            float r = out[i * 2 + 1] * fg;
            // Sanitize NaN/Inf before clamping (std::clamp(NaN, -1, 1) returns NaN, which can mute AUHAL)
            if (!std::isfinite(l)) { l = 0.0f; local_nans++; }
            if (!std::isfinite(r)) { r = 0.0f; local_nans++; }
            if (diag) {
                float al = std::fabs(l), ar = std::fabs(r);
                float mx = (al > ar) ? al : ar;
                if (mx > local_peak) local_peak = mx;
                if (al > 1.0f || ar > 1.0f) local_clips++;
            }
            out[i * 2 + 0] = std::clamp(l, -1.0f, 1.0f);
            out[i * 2 + 1] = std::clamp(r, -1.0f, 1.0f);
        }
        self->focus_gain = fg;
        if (local_nans) self->diag_nans.fetch_add(local_nans, std::memory_order_relaxed);
        if (diag) {
            self->diag_cb_count.fetch_add(1, std::memory_order_relaxed);
            self->diag_frames.fetch_add(inNumberFrames, std::memory_order_relaxed);
            if (local_clips) self->diag_clips.fetch_add(local_clips, std::memory_order_relaxed);
            uint32_t pk = static_cast<uint32_t>(std::min(local_peak, 99.0f) * 1000.0f);
            uint32_t prev = self->diag_peak_x1000.load(std::memory_order_relaxed);
            while (pk > prev && !self->diag_peak_x1000.compare_exchange_weak(prev, pk, std::memory_order_relaxed)) {}
        }
        return noErr;
    }

    static OSStatus default_device_changed_cb(AudioObjectID /*inObjectID*/,
                                              UInt32 /*inNumberAddresses*/,
                                              const AudioObjectPropertyAddress* /*inAddresses*/,
                                              void* inClientData) {
        auto* self = static_cast<CoreAudioDSound*>(inClientData);
        if (self) self->schedule_restart_coreaudio("default output device changed");
        return noErr;
    }

    static void au_is_running_cb(void* inRefCon,
                                 AudioUnit inUnit,
                                 AudioUnitPropertyID /*inID*/,
                                 AudioUnitScope /*inScope*/,
                                 AudioUnitElement /*inElement*/) {
        auto* self = static_cast<CoreAudioDSound*>(inRefCon);
        if (!self || self->shutting_down.load(std::memory_order_acquire)) return;
        UInt32 running = 0;
        UInt32 sz = sizeof(running);
        if (AudioUnitGetProperty(inUnit, kAudioOutputUnitProperty_IsRunning,
                                 kAudioUnitScope_Global, 0, &running, &sz) == noErr && running == 0) {
            self->schedule_restart_coreaudio("AudioUnit stopped unexpectedly");
        }
    }

    void schedule_restart_coreaudio(const char* reason) {
        if (shutting_down.load(std::memory_order_acquire)) return;
        if (restart_pending.exchange(true, std::memory_order_acq_rel)) return;
        std::thread([this, reason]() {
            // Brief debounce so macOS audio route switches (Bluetooth/HDMI/USB) settle cleanly
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            if (!shutting_down.load(std::memory_order_acquire)) {
                restart_coreaudio(reason);
            }
            restart_pending.store(false, std::memory_order_release);
        }).detach();
    }

    bool start_audio_unit_locked() {
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Output;
        desc.componentSubType = kAudioUnitSubType_DefaultOutput;
        desc.componentManufacturer = kAudioUnitManufacturer_Apple;

        AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
        if (!comp) return false;
        if (AudioComponentInstanceNew(comp, &audio_unit) != noErr) return false;

        AudioStreamBasicDescription fmt{};
        fmt.mSampleRate = OUT_SAMPLE_RATE;
        fmt.mFormatID = kAudioFormatLinearPCM;
        fmt.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        fmt.mFramesPerPacket = 1;
        fmt.mChannelsPerFrame = 2;
        fmt.mBitsPerChannel = 32;
        fmt.mBytesPerFrame = 8;
        fmt.mBytesPerPacket = 8;
        AudioUnitSetProperty(audio_unit, kAudioUnitProperty_StreamFormat,
                             kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));

        AURenderCallbackStruct cb{};
        cb.inputProc = render_callback;
        cb.inputProcRefCon = this;
        AudioUnitSetProperty(audio_unit, kAudioUnitProperty_SetRenderCallback,
                             kAudioUnitScope_Input, 0, &cb, sizeof(cb));

        AudioUnitAddPropertyListener(audio_unit, kAudioOutputUnitProperty_IsRunning,
                                     au_is_running_cb, this);

        if (AudioUnitInitialize(audio_unit) != noErr || AudioOutputUnitStart(audio_unit) != noErr) {
            AudioComponentInstanceDispose(audio_unit);
            audio_unit = nullptr;
            return false;
        }
        audio_running.store(true, std::memory_order_release);
        return true;
    }

    void install_device_listener_locked() {
        if (device_listener_installed) return;
        AudioObjectPropertyAddress addr{
            kAudioHardwarePropertyDefaultOutputDevice,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        if (AudioObjectAddPropertyListener(kAudioObjectSystemObject, &addr,
                                           default_device_changed_cb, this) == noErr) {
            device_listener_installed = true;
        }
    }

    bool init_coreaudio() {
        if (audio_running.load(std::memory_order_acquire)) return true;
        std::lock_guard<std::mutex> ilk(audio_init_mtx);
        if (audio_running.load(std::memory_order_relaxed) || shutting_down.load(std::memory_order_acquire)) return true;
        install_device_listener_locked();
        if (!start_audio_unit_locked()) {
            std::fprintf(stderr, "[DSOUND/CoreAudio] AudioUnit unavailable (using virtual clock fallback)\n");
            return false;
        }
        std::fprintf(stderr, "[DSOUND/CoreAudio] CoreAudio 48kHz Stereo output started\n");
        return true;
    }

    void restart_coreaudio(const char* reason) {
        std::lock_guard<std::mutex> ilk(audio_init_mtx);
        if (shutting_down.load(std::memory_order_acquire)) return;
        std::fprintf(stderr, "[DSOUND/CoreAudio] Reinitializing audio output (%s)\n", reason);
        audio_running.store(false, std::memory_order_release);
        if (audio_unit) {
            AudioUnitRemovePropertyListenerWithUserData(audio_unit, kAudioOutputUnitProperty_IsRunning,
                                                        au_is_running_cb, this);
            AudioOutputUnitStop(audio_unit);
            AudioUnitUninitialize(audio_unit);
            AudioComponentInstanceDispose(audio_unit);
            audio_unit = nullptr;
        }
        if (start_audio_unit_locked()) {
            std::fprintf(stderr, "[DSOUND/CoreAudio] Audio output recovered cleanly\n");
        } else {
            std::fprintf(stderr, "[DSOUND/CoreAudio] AudioUnit restart failed (virtual clock active)\n");
        }
    }

    void advance_virtual_cursor_if_needed(const std::shared_ptr<DSoundBufferObj>& b) {
        if (audio_running.load(std::memory_order_relaxed) || !b->is_playing()) return;
        uint64_t t = now_ns();
        if (b->last_clock_ns == 0) { b->last_clock_ns = t; return; }
        double dt = static_cast<double>(t - b->last_clock_ns) * 1e-9;
        b->last_clock_ns = t;
        if (dt <= 0.0 || dt > 1.0) return;
        uint32_t total_frames = b->block_align ? (b->buffer_bytes / b->block_align) : 0;
        if (total_frames == 0) return;
        double pos = b->play_frame.load(std::memory_order_relaxed) + dt * static_cast<double>(b->freq.load(std::memory_order_relaxed));
        if (b->looping.load(std::memory_order_relaxed)) pos = std::fmod(pos, static_cast<double>(total_frames));
        else if (pos >= total_frames) { pos = 0; b->set_playing(false); }
        b->play_frame.store(pos, std::memory_order_relaxed);
    }

    void shutdown_coreaudio() {
        shutting_down.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> ilk(audio_init_mtx);
        audio_running.store(false, std::memory_order_release);
        if (device_listener_installed) {
            AudioObjectPropertyAddress addr{
                kAudioHardwarePropertyDefaultOutputDevice,
                kAudioObjectPropertyScopeGlobal,
                kAudioObjectPropertyElementMain
            };
            AudioObjectRemovePropertyListener(kAudioObjectSystemObject, &addr,
                                              default_device_changed_cb, this);
            device_listener_installed = false;
        }
        if (audio_unit) {
            AudioUnitRemovePropertyListenerWithUserData(audio_unit, kAudioOutputUnitProperty_IsRunning,
                                                        au_is_running_cb, this);
            AudioOutputUnitStop(audio_unit);
            AudioUnitUninitialize(audio_unit);
            AudioComponentInstanceDispose(audio_unit);
            audio_unit = nullptr;
        }
    }

    void rebuild_active_list() {
        std::vector<std::shared_ptr<DSoundBufferObj>> next_list;
        next_list.reserve(buffers.size());
        for (const auto& [_, b] : buffers) next_list.push_back(b);
        std::vector<std::shared_ptr<DSoundBufferObj>> old_list;
        {
            std::lock_guard<std::mutex> llk(list_mtx);
            old_list.swap(active_list);
            active_list.swap(next_list);
        }
        // old_list is destroyed here outside list_mtx (never on the CoreAudio RT thread)
    }
};

CoreAudioDSound& g_ds() {
    static CoreAudioDSound* inst = new CoreAudioDSound();
    return *inst;
}

uint32_t alloc_com(uint32_t vt, uint32_t id) {
    uint32_t va = GuestMemory::instance().alloc_com_mem(16u, 16u);
    mem_w32(va + 0, vt);
    mem_w32(va + 4, id);
    return va;
}

uint32_t ds_stub(const std::string& name, uint32_t nargs, uint32_t ret = DS_OK_VAL) {
    return Dispatch::instance().register_com_thunk(name, [nargs, ret](X86Context* c) {
        ret_stdcall(c, nargs, ret);
    });
}

std::once_flag g_ds_vtables_once;

void build_dsound_vtables() {
    std::call_once(g_ds_vtables_once, []() {
    auto& s = g_ds();
    auto& d = Dispatch::instance();

    auto th = [&](const char* name, auto&& fn) {
        return d.register_com_thunk(name, std::forward<decltype(fn)>(fn));
    };

    // ---- IDirectSoundBuffer8 (24 slots: 0..23) ----
    {
        std::vector<uint32_t> vt(24);
        vt[0] = th("DSBuf::QI", [](X86Context* c) {
            uint32_t self_va = stack_arg(c, 0), riid = stack_arg(c, 1), ppv = stack_arg(c, 2);
            if (!ppv) { ret_stdcall(c, 3, DSERR_INVALIDPARAM); return; }
            mem_w32(ppv, 0);
            if (!riid || (std::memcmp(g_mem + riid, kIID_IUnknown, 16) != 0 &&
                          std::memcmp(g_mem + riid, kIID_IDirectSoundBuffer, 16) != 0 &&
                          std::memcmp(g_mem + riid, kIID_IDirectSoundBuffer8, 16) != 0)) {
                ret_stdcall(c, 3, DSERR_NOINTERFACE);
                return;
            }
            uint32_t id = mem_r32(self_va + 4);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id)) g.buffers[id]->ref_count++;
            mem_w32(ppv, self_va);
            ret_stdcall(c, 3, DS_OK_VAL);
        });
        vt[1] = th("DSBuf::AddRef", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 1;
            if (g.buffers.count(id)) r = ++g.buffers[id]->ref_count;
            ret_stdcall(c, 1, r);
        });
        vt[2] = th("DSBuf::Release", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t r = 0;
            auto it = g.buffers.find(id);
            if (it != g.buffers.end()) {
                if (it->second->ref_count > 1) {
                    r = --it->second->ref_count;
                } else {
                    it->second->set_playing(false);
                    // Defer heap_free(guest_ring_va) to ~DSoundBufferObj() so an
                    // in-flight CoreAudio render_callback holding a shared_ptr
                    // snapshot can never dereference freed guest ring memory.
                    g.buffers.erase(it);
                    g.rebuild_active_list();
                    r = 0;
                }
            }
            ret_stdcall(c, 1, r);
        });
        vt[3] = th("DSBuf::GetCaps", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), pcaps = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pcaps && g.buffers.count(id)) {
                auto& b = g.buffers[id];
                mem_w32(pcaps + 0, 20);
                mem_w32(pcaps + 4, b->caps_flags);
                mem_w32(pcaps + 8, b->buffer_bytes);
                mem_w32(pcaps + 12, 0);
                mem_w32(pcaps + 16, 0);
            }
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[4] = th("DSBuf::GetCurrentPosition", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t pplay = stack_arg(c, 1), pwrite = stack_arg(c, 2);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t pb = 0, wb = 0;
            if (g.buffers.count(id)) {
                auto& b = g.buffers[id];
                g.advance_virtual_cursor_if_needed(b);
                pb = b->current_play_byte();
                wb = g.safe_write_cursor_byte(b);
                if (audio_diag_enabled() && !b->is_primary) {
                    uint64_t t = g.now_ns();
                    uint64_t prev = g.diag_last_log_ns.load(std::memory_order_relaxed);
                    if (t - prev >= 2000000000ULL &&
                        g.diag_last_log_ns.compare_exchange_strong(prev, t, std::memory_order_relaxed)) {
                        uint64_t cbs = g.diag_cb_count.exchange(0, std::memory_order_relaxed);
                        uint64_t frms = g.diag_frames.exchange(0, std::memory_order_relaxed);
                        uint64_t nans = g.diag_nans.exchange(0, std::memory_order_relaxed);
                        uint64_t clips = g.diag_clips.exchange(0, std::memory_order_relaxed);
                        uint32_t peak = g.diag_peak_x1000.exchange(0, std::memory_order_relaxed);
                        std::fprintf(stderr,
                                     "[AUDIO_DIAG] 2s: cbs=%llu frames=%llu cb_sz=%u peak=%.3f clips=%llu nans=%llu pb=%u wb=%u/%u\n",
                                     static_cast<unsigned long long>(cbs),
                                     static_cast<unsigned long long>(frms),
                                     g.last_cb_frames.load(std::memory_order_relaxed),
                                     static_cast<double>(peak) * 0.001,
                                     static_cast<unsigned long long>(clips),
                                     static_cast<unsigned long long>(nans),
                                     pb, wb, b->buffer_bytes);
                    }
                }
            }
            if (pplay)  mem_w32(pplay, pb);
            if (pwrite) mem_w32(pwrite, wb);
            ret_stdcall(c, 3, DS_OK_VAL);
        });
        vt[5] = th("DSBuf::GetFormat", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t pwfx = stack_arg(c, 1), sz = stack_arg(c, 2), pwritten = stack_arg(c, 3);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id)) {
                auto& b = g.buffers[id];
                if (pwfx && sz >= 18) {
                    mem_w16(pwfx + 0, b->format_tag);
                    mem_w16(pwfx + 2, b->channels);
                    mem_w32(pwfx + 4, b->sample_rate);
                    mem_w32(pwfx + 8, b->sample_rate * b->block_align);
                    mem_w16(pwfx + 12, b->block_align);
                    mem_w16(pwfx + 14, b->bits_per_sample);
                    mem_w16(pwfx + 16, 0);
                }
                if (pwritten) mem_w32(pwritten, 18);
            }
            ret_stdcall(c, 4, DS_OK_VAL);
        });
        vt[6] = th("DSBuf::GetVolume", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), pv = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pv && g.buffers.count(id)) mem_w32(pv, static_cast<uint32_t>(g.buffers[id]->volume_mb.load()));
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[7] = th("DSBuf::GetPan", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), pp = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pp && g.buffers.count(id)) mem_w32(pp, static_cast<uint32_t>(g.buffers[id]->pan_mb.load()));
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[8] = th("DSBuf::GetFrequency", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), pf = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pf && g.buffers.count(id)) mem_w32(pf, g.buffers[id]->freq.load());
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[9] = th("DSBuf::GetStatus", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), ps = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t st = 0;
            if (g.buffers.count(id)) {
                auto& b = g.buffers[id];
                g.advance_virtual_cursor_if_needed(b);
                if (b->is_playing()) {
                    st |= DSBSTATUS_PLAYING;
                    if (b->looping.load(std::memory_order_relaxed)) st |= DSBSTATUS_LOOPING;
                }
            }
            if (ps) mem_w32(ps, st);
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[10] = ds_stub("DSBuf::Initialize", 3, DS_OK_VAL);
        vt[11] = th("DSBuf::Lock", [](X86Context* c) {
            // (this, dwOffset, dwBytes, ppvAudioPtr1, pdwAudioBytes1, ppvAudioPtr2, pdwAudioBytes2, dwFlags)
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t off = stack_arg(c, 1), bytes = stack_arg(c, 2);
            uint32_t pp1 = stack_arg(c, 3), pb1 = stack_arg(c, 4);
            uint32_t pp2 = stack_arg(c, 5), pb2 = stack_arg(c, 6);
            uint32_t flags = stack_arg(c, 7);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (!g.buffers.count(id)) { ret_stdcall(c, 8, DSERR_INVALIDPARAM); return; }
            auto& b = g.buffers[id];
            if (b->buffer_bytes == 0) { ret_stdcall(c, 8, DSERR_INVALIDPARAM); return; }
            g.advance_virtual_cursor_if_needed(b);
            if (flags & 0x2u) { off = 0; bytes = b->buffer_bytes; } // DSBLOCK_ENTIREBUFFER
            else if (flags & 0x1u) {
                // DSBLOCK_FROMWRITECURSOR: frame-aligned safe write cursor ahead of CoreAudio read window
                off = g.safe_write_cursor_byte(b);
            }
            off %= b->buffer_bytes;
            bytes = std::min(bytes, b->buffer_bytes);
            uint32_t n1 = std::min(bytes, b->buffer_bytes - off);
            uint32_t n2 = bytes - n1;
            if (pp1) mem_w32(pp1, b->guest_ring_va + off);
            if (pb1) mem_w32(pb1, n1);
            if (pp2) mem_w32(pp2, n2 ? b->guest_ring_va : 0u);
            if (pb2) mem_w32(pb2, n2);
            ret_stdcall(c, 8, DS_OK_VAL);
        });
        vt[12] = th("DSBuf::Play", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t flags = stack_arg(c, 3);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id)) {
                auto& b = g.buffers[id];
                b->looping.store((flags & DSBPLAY_LOOPING) != 0, std::memory_order_relaxed);
                b->last_clock_ns = g.now_ns();
                b->set_playing(true);
            }
            ret_stdcall(c, 4, DS_OK_VAL);
        });
        vt[13] = th("DSBuf::SetCurrentPosition", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), pos = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id) && g.buffers[id]->block_align > 0) {
                auto& b = g.buffers[id];
                b->play_frame.store(static_cast<double>(pos / b->block_align), std::memory_order_release);
            }
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[14] = th("DSBuf::SetFormat", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), pwfx = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pwfx && g.buffers.count(id)) {
                g.buffers[id]->parse_waveformat(pwfx);
            }
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[15] = th("DSBuf::SetVolume", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            int32_t vol = static_cast<int32_t>(stack_arg(c, 1));
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id)) g.buffers[id]->volume_mb.store(vol);
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[16] = th("DSBuf::SetPan", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            int32_t pan = static_cast<int32_t>(stack_arg(c, 1));
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id)) g.buffers[id]->pan_mb.store(pan);
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[17] = th("DSBuf::SetFrequency", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), freq = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id)) {
                auto& b = g.buffers[id];
                b->freq.store(freq ? freq : b->sample_rate);
            }
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[18] = th("DSBuf::Stop", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id)) g.buffers[id]->set_playing(false);
            ret_stdcall(c, 1, DS_OK_VAL);
        });
        vt[19] = ds_stub("DSBuf::Unlock", 5, DS_OK_VAL);
        vt[20] = ds_stub("DSBuf::Restore", 1, DS_OK_VAL);
        vt[21] = ds_stub("DSBuf::SetFX", 4, DS_OK_VAL);
        vt[22] = ds_stub("DSBuf::AcquireResources", 4, DS_OK_VAL);
        vt[23] = ds_stub("DSBuf::GetObjectInPath", 5, DSERR_INVALIDPARAM);
        s.vt_buf = d.create_com_vtable(vt);
    }

    // ---- IDirectSound8 (12 slots: 0..11) ----
    {
        std::vector<uint32_t> vt(12);
        vt[0] = th("DS8::QI", [](X86Context* c) {
            uint32_t self_va = stack_arg(c, 0), ppv = stack_arg(c, 2);
            if (ppv) mem_w32(ppv, self_va);
            ret_stdcall(c, 3, DS_OK_VAL);
        });
        vt[1] = ds_stub("DS8::AddRef", 1, 2);
        vt[2] = ds_stub("DS8::Release", 1, 1);
        vt[3] = th("DS8::CreateSoundBuffer", [](X86Context* c) {
            // (this, pcDSBufferDesc, ppDSBuffer, pUnkOuter)
            uint32_t pdesc = stack_arg(c, 1), ppbuf = stack_arg(c, 2);
            if (!pdesc || !ppbuf) { ret_stdcall(c, 4, DSERR_INVALIDPARAM); return; }

            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            auto b = std::make_shared<DSoundBufferObj>();
            b->id = g.next_id++;
            b->caps_flags = mem_r32(pdesc + 4);
            b->buffer_bytes = mem_r32(pdesc + 8);
            uint32_t pwfx = mem_r32(pdesc + 16);
            b->is_primary = (b->caps_flags & DSBCAPS_PRIMARYBUFFER) != 0;

            if (pwfx) b->parse_waveformat(pwfx);
            if (b->is_primary && b->buffer_bytes == 0) b->buffer_bytes = 65536u;
            if (b->buffer_bytes > 0) {
                b->guest_ring_va = GuestMemory::instance().heap_alloc(b->buffer_bytes, true);
            }
            g.buffers[b->id] = b;
            g.rebuild_active_list();
            uint32_t bva = alloc_com(g.vt_buf, b->id);
            mem_w32(ppbuf, bva);
            if (!b->is_primary) {
                std::fprintf(stderr, "[DSOUND/CoreAudio] CreateSoundBuffer(bytes=%u, %uHz %uch %ubit%s) -> 0x%08X\n",
                             b->buffer_bytes, b->sample_rate, b->channels, b->bits_per_sample,
                             b->is_float ? " float" : "", bva);
            }
            ret_stdcall(c, 4, DS_OK_VAL);
        });
        vt[4] = th("DS8::GetCaps", [](X86Context* c) {
            uint32_t pc = stack_arg(c, 1);
            if (pc) {
                std::memset(g_mem + pc + 4, 0, 92);
                mem_w32(pc + 4, 0x0000035Fu); // DSCAPS_PRIMARYSTEREO/16BIT/CONTINUOUSRATE/SECONDARY*
                mem_w32(pc + 8, 8000);
                mem_w32(pc + 12, 96000);
                mem_w32(pc + 16, 1);
                mem_w32(pc + 20, 64);
                mem_w32(pc + 24, 64);
                mem_w32(pc + 28, 64);
            }
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[5] = ds_stub("DS8::DuplicateSoundBuffer", 3, DSERR_INVALIDPARAM);
        vt[6] = ds_stub("DS8::SetCooperativeLevel", 3, DS_OK_VAL);
        vt[7] = ds_stub("DS8::Compact", 1, DS_OK_VAL);
        vt[8] = th("DS8::GetSpeakerConfig", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1); if (p) mem_w32(p, g_ds().speaker_config);
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[9] = th("DS8::SetSpeakerConfig", [](X86Context* c) {
            g_ds().speaker_config = stack_arg(c, 1);
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        vt[10] = ds_stub("DS8::Initialize", 2, DS_OK_VAL);
        vt[11] = th("DS8::VerifyCertification", [](X86Context* c) {
            uint32_t p = stack_arg(c, 1); if (p) mem_w32(p, 0); // DS_CERTIFIED
            ret_stdcall(c, 2, DS_OK_VAL);
        });
        s.vt_ds8 = d.create_com_vtable(vt);
    }
    });
}

BpFunc g_orig_stream_play_0082E940 = nullptr;

void hook_stream_play_0082E940(X86Context* ctx) {
    uint32_t cmd = stack_arg(ctx, 0);
    uint32_t mod = (cmd >= 0x10000u && cmd < 0xF0000000u) ? mem_r32(cmd + 4u) : 0u;
    uint32_t slot_hdr = 0u;
    uint32_t slot_ext = 0u;
    bool was_idle = false;
    float prev_168 = 0.0f;
    float play_token = 0.0f;
    std::string stream_path;
    const bool diag = audio_diag_enabled();

    if (mod >= 0x10000u && mod < 0xF0000000u) {
        uint32_t slot_idx = mem_r8(mod + 0x17Fu);
        uint32_t hdr_off  = mem_r16(mod + 0x17Cu);
        uint32_t ext_base = mem_r32(mod + 0x58u);
        slot_hdr = mod + hdr_off + (slot_idx << 5);
        slot_ext = ext_base ? (ext_base + slot_idx * 0x88u) : 0u;
        was_idle = (mem_r8(slot_hdr + 0x1Eu) == 0u);
        prev_168 = mem_rf32(mod + 0x168u);
        play_token = mem_rf32(cmd + 0x38u);
        if (was_idle) {
            stream_path = read_guest_cstr(cmd + 0x50u, 260u);
        }
    }

    g_orig_stream_play_0082E940(ctx);

    if (was_idle && mod && slot_hdr && slot_ext) {
        uint8_t post_state = mem_r8(slot_hdr + 0x1Eu);
        uint8_t mode = mem_r8(slot_ext + 0x79u);
        uint8_t notify = mem_r8(slot_ext + 0x7Bu);
        if (diag) {
            std::fprintf(stderr,
                         "[AUDIO_DIAG] StreamPlay('%s') token=%.0f mode=%u notify=%u post_state=%u stream_ptr=0x%08X\n",
                         stream_path.c_str(), play_token, mode, notify, post_state, mem_r32(slot_ext + 0x20u));
        }
        // In Burnout Paradise PC retail data, SndPlayer1_CgsStreamMod::Play (0x0082E940) writes
        // mod+0x168 = play_token BEFORE calling CgsStreamMgr::OpenStream. When OpenStream fails
        // (e.g. NEVER_HEARD_OF_IT.SNS, which is referenced by EA Trax in BURNOUTGLOBALDATA.BIN
        // but missing from PC retail SOUND\STREAMS\, or any other missing .SNS stream), L_0082EA5C
        // resets slot_hdr+0x1E = 0 and returns while leaving mod+0x168 == play_token and
        // mod+0x28 < play_token. Because func_0082E650 cmd_id=2 (IsFinished(token), polled every
        // frame by CgsStreamVoice::Update at 0x00828A60) checks `token <= mod+0x168`, it returns
        // 0.0f ("still playing") forever — leaving B5AudioMusicManager stuck in silent PLAYING
        // until an unrelated state change explicitly stops the music voice.
        //
        // Restoring mod+0x168 to its pre-call value (guaranteed < play_token) while leaving
        // mod+0x164 == play_token matches the engine's intended IsFinished contract: cmd_id=2
        // sees the Play command ran (mod+0x164 >= token) and did not start (token > mod+0x168),
        // returning 1.0f as soon as no active slot remains so EA Trax immediately advances.
        if (post_state == 0u) {
            float restored_168 = (prev_168 < play_token) ? prev_168 : 0.0f;
            mem_wf32(mod + 0x168u, restored_168);

            // If no other slot on this module is active, zero remaining time immediately so
            // IsFinished(play_token) returns 1.0f even before the next SndPlayer1 tick.
            uint32_t num_slots = mem_r8(mod + 0x182u);
            uint32_t hdr_base = mod + mem_r16(mod + 0x17Cu);
            bool any_active = false;
            for (uint32_t s = 0; s < num_slots && s < 16u; ++s) {
                uint8_t st = mem_r8(hdr_base + (s << 5) + 0x1Eu);
                if (st != 0u && st != 4u) { any_active = true; break; }
            }
            if (!any_active) {
                mem_wf64(mod + 0x30u, 0.0);
                mem_wf64(mod + 0x38u, 0.0);
            }

            // Also mirror func_0082F1D0 (L_0082F25C) for callers that request RWAC voice-finish notify.
            if (notify == 1u) {
                uint32_t voice = mem_r32(mod + 0x08u);
                if (voice >= 0x10000u && voice < 0xF0000000u && mem_r8(voice + 0x47u) == 0u) {
                    mem_wf32(voice + 0x30u, mem_rf32(voice + 0x28u));
                    mem_w8(voice + 0x47u, 1u);
                    uint32_t rwac = mem_r32(voice + 0x10u);
                    if (rwac >= 0x10000u && rwac < 0xF0000000u) {
                        uint32_t idx = mem_r32(rwac + 0x10A8u);
                        if (idx < 1024u) {
                            mem_w32(rwac + idx * 4u + 0xA8u, voice);
                            mem_w32(rwac + 0x10A8u, idx + 1u);
                        }
                    }
                }
            }
            std::fprintf(stderr,
                         "[AUDIO] Stream open failed for '%s' — marked token %.0f finished (notify=%u) so playlist advances cleanly\n",
                         stream_path.c_str(), play_token, notify);
        }
    }
}

}  // namespace

void install_audio_hooks() {
    // Locate SndPlayer1_CgsStreamMod::Play by unique byte signature so both OEP 0x009AA265
    // and shifted v1.1.0.0 builds (e.g. OEP 0x009AA04B) hook the exact right function safely.
    uint32_t play_va = GuestMemory::instance().find_text_pattern_unique(
        "83 EC 18 53 8B 5C 24 20 D9 43 38 55 56 57 8B 7B 04 "
        "0F B6 B7 7F 01 00 00 D9 9F 64 01 00 00 0F B7 8F 7C 01 00 00");
    if (play_va == 0u) {
        std::fprintf(stderr, "[WARN] SndPlayer1_CgsStreamMod::Play signature not found — skipping hook\n");
        return;
    }
    g_orig_stream_play_0082E940 = Dispatch::instance().override_text_func(play_va, hook_stream_play_0082E940);
    if (!g_orig_stream_play_0082E940) {
        std::fprintf(stderr, "[WARN] Failed to hook SndPlayer1_CgsStreamMod::Play (0x%08X)\n", play_va);
    }
}

void prewarm_audio() {
    std::thread([]() {
        g_ds().init_coreaudio();
    }).detach();
}

void shutdown_audio() {
    g_ds().shutdown_coreaudio();
}

void register_audio() {
    auto& d = Dispatch::instance();
    auto create_ds = [](X86Context* c) {
        uint32_t ppds = stack_arg(c, 1);
        build_dsound_vtables();
        auto& g = g_ds();
        g.init_coreaudio();
        std::lock_guard<std::mutex> lk(g.mtx);
        if (!g.ds8_va) g.ds8_va = alloc_com(g.vt_ds8, 1);
        if (ppds) mem_w32(ppds, g.ds8_va);
        std::fprintf(stderr, "[DSOUND/CoreAudio] DirectSoundCreate(8) -> 0x%08X\n", g.ds8_va);
        ret_stdcall(c, 3, DS_OK_VAL);
    };
    d.register_import("DSOUND.dll", "Ordinal_1", create_ds);  // DirectSoundCreate
    d.register_import("DSOUND.dll", "Ordinal_11", create_ds); // DirectSoundCreate8
    d.register_import("DSOUND.dll", "Ordinal_9", [](X86Context* c) { // GetDeviceID
        uint32_t pguid_dst = stack_arg(c, 1);
        if (pguid_dst) {
            // Non-zero stable GUID for macOS CoreAudio default output device
            // (Burnout RWAC checks GUID != all-zero to initialize playback buffers)
            static const uint8_t kCoreAudioGuid[16] = {
                0x45, 0x52, 0x4F, 0x43, 0x55, 0x41, 0x49, 0x44,
                0x4F, 0x4D, 0x41, 0x43, 0x4F, 0x53, 0x00, 0x01
            };
            std::memcpy(g_mem + pguid_dst, kCoreAudioGuid, 16);
        }
        ret_stdcall(c, 2, DS_OK_VAL);
    });
}

}  // namespace bp::win32
