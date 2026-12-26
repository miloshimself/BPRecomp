#import <AudioToolbox/AudioToolbox.h>
#import <CoreAudio/CoreAudio.h>

#include "dispatch.h"
#include "memory.h"
#include "win32_common.h"

#include <mach/mach_time.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace bp::win32 {

namespace {

constexpr uint32_t DS_OK_VAL              = 0x00000000u;
constexpr uint32_t DSERR_INVALIDPARAM     = 0x80070057u;
constexpr uint32_t DSBCAPS_PRIMARYBUFFER  = 0x00000001u;
constexpr uint32_t DSBPLAY_LOOPING        = 0x00000001u;
constexpr uint32_t DSBSTATUS_PLAYING      = 0x00000001u;
constexpr uint32_t DSBSTATUS_LOOPING      = 0x00000004u;

constexpr uint32_t OUT_SAMPLE_RATE        = 48000u;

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

    std::atomic<bool> playing{false};
    std::atomic<bool> looping{false};
    std::atomic<double> play_frame{0.0}; // fractional frame position inside ring
    std::atomic<uint64_t> play_gen{0};   // bumped on Play() to prevent stale stop writes
    std::atomic<uint64_t> pos_gen{0};    // bumped on SetCurrentPosition() to prevent clobber
    std::atomic<int32_t> volume_mb{0};   // millibels (-10000..0)
    std::atomic<int32_t> pan_mb{0};      // millibels (-10000..10000)
    std::atomic<uint32_t> freq{48000};
    uint64_t last_clock_ns = 0;
    bool logged_nonzero = false;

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
        uint32_t f = static_cast<uint32_t>(std::fmod(play_frame.load(std::memory_order_relaxed), static_cast<double>(total_frames)));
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
    float focus_gain = 1.0f;
    mach_timebase_info_data_t tb{};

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
        std::memset(out, 0, inNumberFrames * 2u * sizeof(float));

        // Lock list_mtx directly: it is ONLY ever taken on buffer create/destroy (never during
        // GetCurrentPosition/Lock/Play/SetVolume), eliminating try_lock() silence dropouts and
        // avoiding any std::vector allocation or shared_ptr destruction on the RT audio thread.
        std::lock_guard<std::mutex> llk(self->list_mtx);

        for (const auto& b : self->active_list) {
            if (!b || b->is_primary || !b->playing.load(std::memory_order_acquire)) continue;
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
            uint64_t pg0 = b->play_gen.load(std::memory_order_acquire);
            uint64_t cg0 = b->pos_gen.load(std::memory_order_acquire);
            double pos = b->play_frame.load(std::memory_order_relaxed);
            bool loop = b->looping.load(std::memory_order_relaxed);
            const uint8_t* ring = g_mem + b->guest_ring_va;
            uint16_t ch = b->channels;
            uint16_t bps = b->bits_per_sample;
            bool finished_nonloop = false;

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
                const uint8_t* frame_ptr = ring + fi * b->block_align;
                float sl = 0.0f, sr = 0.0f;
                auto rd_sample = [&](int c) -> float {
                    if (bps == 16) {
                        int16_t s = 0;
                        std::memcpy(&s, frame_ptr + c * 2, 2);
                        return static_cast<float>(s) * (1.0f / 32768.0f);
                    } else if (bps == 32 && b->is_float) {
                        float f = 0.0f;
                        std::memcpy(&f, frame_ptr + c * 4, 4);
                        return f;
                    } else if (bps == 32) {
                        int32_t s = 0;
                        std::memcpy(&s, frame_ptr + c * 4, 4);
                        return static_cast<float>(s) * (1.0f / 2147483648.0f);
                    } else if (bps == 8) {
                        return (static_cast<float>(frame_ptr[c]) - 128.0f) * (1.0f / 128.0f);
                    }
                    return 0.0f;
                };
                if (ch == 1) {
                    sl = sr = rd_sample(0);
                } else if (ch == 2) {
                    sl = rd_sample(0); sr = rd_sample(1);
                } else if (ch == 4) {
                    // Quad fold-down (FL, FR, RL, RR)
                    sl = rd_sample(0) + 0.707f * rd_sample(2);
                    sr = rd_sample(1) + 0.707f * rd_sample(3);
                } else if (ch >= 6) {
                    // 5.1 ITU fold-down (FL, FR, FC, LFE, RL, RR) -> Stereo
                    float fl = rd_sample(0), fr = rd_sample(1), fc = rd_sample(2),
                          lfe = rd_sample(3), rl = rd_sample(4), rr = rd_sample(5);
                    sl = fl + 0.707f * fc + 0.5f * lfe + 0.707f * rl;
                    sr = fr + 0.707f * fc + 0.5f * lfe + 0.707f * rr;
                } else {
                    sl = rd_sample(0); sr = rd_sample(1);
                }
                if (!b->logged_nonzero && (std::fabs(sl) > 1e-4f || std::fabs(sr) > 1e-4f)) {
                    b->logged_nonzero = true;
                    std::fprintf(stderr, "[DSOUND/CoreAudio] Live non-zero PCM streaming on buffer #%u (%uHz %uch %ubit%s)\n",
                                 b->id, b->sample_rate, b->channels, b->bits_per_sample, b->is_float ? " float" : "");
                }
                out[i * 2 + 0] += sl * lg;
                out[i * 2 + 1] += sr * rg;
                pos += step;
            }
            if (loop && pos >= static_cast<double>(total_frames)) {
                pos = std::fmod(pos, static_cast<double>(total_frames));
            }
            // Only update play_frame / playing if guest did not concurrently call SetCurrentPosition / Play
            if (b->pos_gen.load(std::memory_order_acquire) == cg0) {
                b->play_frame.store(pos, std::memory_order_relaxed);
            }
            if (finished_nonloop && b->play_gen.load(std::memory_order_acquire) == pg0) {
                b->playing.store(false, std::memory_order_release);
            }
        }

        // Smoothly mute master output when app loses focus (e.g., Mission Control)
        // while keeping all buffer play cursors advancing in exact lockstep with video/game time.
        const float target_gain = is_app_focused() ? 1.0f : 0.0f;
        const float ramp_step = 1.0f / 480.0f; // ~10ms de-click ramp at 48kHz
        float fg = self->focus_gain;
        for (UInt32 i = 0; i < inNumberFrames; ++i) {
            if (fg < target_gain) fg = std::min(target_gain, fg + ramp_step);
            else if (fg > target_gain) fg = std::max(target_gain, fg - ramp_step);
            out[i * 2 + 0] = std::clamp(out[i * 2 + 0] * fg, -1.0f, 1.0f);
            out[i * 2 + 1] = std::clamp(out[i * 2 + 1] * fg, -1.0f, 1.0f);
        }
        self->focus_gain = fg;
        return noErr;
    }

    bool init_coreaudio() {
        if (audio_running.load(std::memory_order_acquire)) return true;
        std::lock_guard<std::mutex> ilk(audio_init_mtx);
        if (audio_running.load(std::memory_order_relaxed)) return true;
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

        if (AudioUnitInitialize(audio_unit) != noErr || AudioOutputUnitStart(audio_unit) != noErr) {
            AudioComponentInstanceDispose(audio_unit);
            audio_unit = nullptr;
            std::fprintf(stderr, "[DSOUND/CoreAudio] AudioUnit unavailable (using virtual clock fallback)\n");
            return false;
        }
        audio_running.store(true, std::memory_order_release);
        std::fprintf(stderr, "[DSOUND/CoreAudio] CoreAudio 48kHz Stereo output started\n");
        return true;
    }

    void advance_virtual_cursor_if_needed(const std::shared_ptr<DSoundBufferObj>& b) {
        if (audio_running.load(std::memory_order_relaxed) || !b->playing.load(std::memory_order_relaxed)) return;
        uint64_t t = now_ns();
        if (b->last_clock_ns == 0) { b->last_clock_ns = t; return; }
        double dt = static_cast<double>(t - b->last_clock_ns) * 1e-9;
        b->last_clock_ns = t;
        if (dt <= 0.0 || dt > 1.0) return;
        uint32_t total_frames = b->block_align ? (b->buffer_bytes / b->block_align) : 0;
        if (total_frames == 0) return;
        double pos = b->play_frame.load(std::memory_order_relaxed) + dt * static_cast<double>(b->freq.load(std::memory_order_relaxed));
        if (b->looping.load(std::memory_order_relaxed)) pos = std::fmod(pos, static_cast<double>(total_frames));
        else if (pos >= total_frames) { pos = 0; b->playing.store(false); }
        b->play_frame.store(pos, std::memory_order_relaxed);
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

void build_dsound_vtables() {
    auto& s = g_ds();
    auto& d = Dispatch::instance();
    if (s.vt_ds8 != 0) return;

    auto th = [&](const char* name, ThunkHandler fn) {
        return d.register_com_thunk(name, fn);
    };

    // ---- IDirectSoundBuffer8 (24 slots: 0..23) ----
    {
        std::vector<uint32_t> vt(24);
        vt[0] = th("DSBuf::QI", [](X86Context* c) {
            uint32_t self_va = stack_arg(c, 0), ppv = stack_arg(c, 2);
            if (ppv) mem_w32(ppv, self_va);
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
                    it->second->playing.store(false);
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
                uint32_t lead = std::min<uint32_t>(2048u, b->buffer_bytes / 4u);
                wb = b->buffer_bytes ? ((pb + lead) % b->buffer_bytes) : 0;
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
                if (g.buffers[id]->playing.load()) st |= DSBSTATUS_PLAYING;
                if (g.buffers[id]->looping.load()) st |= DSBSTATUS_LOOPING;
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
            if (flags & 0x2u) { off = 0; bytes = b->buffer_bytes; } // DSBLOCK_ENTIREBUFFER
            else if (flags & 0x1u) {
                // DSBLOCK_FROMWRITECURSOR: lock starting at the safe write cursor ahead of play cursor
                uint32_t pb = b->current_play_byte();
                uint32_t lead = std::min<uint32_t>(2048u, b->buffer_bytes / 4u);
                off = (pb + lead) % b->buffer_bytes;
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
                b->play_gen.fetch_add(1u, std::memory_order_release);
                b->playing.store(true, std::memory_order_release);
            }
            ret_stdcall(c, 4, DS_OK_VAL);
        });
        vt[13] = th("DSBuf::SetCurrentPosition", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4), pos = stack_arg(c, 1);
            auto& g = g_ds(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.buffers.count(id) && g.buffers[id]->block_align > 0) {
                auto& b = g.buffers[id];
                b->play_frame.store(static_cast<double>(pos / b->block_align), std::memory_order_relaxed);
                b->pos_gen.fetch_add(1u, std::memory_order_release);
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
            if (g.buffers.count(id)) g.buffers[id]->playing.store(false);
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
}

}  // namespace

void prewarm_audio() {
    std::thread([]() {
        g_ds().init_coreaudio();
    }).detach();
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
