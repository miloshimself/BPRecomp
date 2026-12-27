#pragma once

#include "dispatch.h"
#include "memory.h"
#include "x86_context.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <unistd.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace bp::win32 {

// ---- Calling convention helpers (32-bit x86 Win32 ABI) ----
static inline uint32_t stack_arg(const X86Context* ctx, uint32_t index) {
    return mem_r32(ctx->esp + 4u + index * 4u);
}

static inline void ret_stdcall(X86Context* ctx, uint32_t num_args, uint32_t retval) {
    ctx->eax = retval;
    ctx->esp += 4u + num_args * 4u;
}

static inline void ret_cdecl(X86Context* ctx, uint32_t retval) {
    ctx->eax = retval;
    ctx->esp += 4u;
}

static inline void set_last_error(X86Context* ctx, uint32_t err) {
    if (ctx->fs_base) mem_w32(ctx->fs_base + 0x34u, err);
}

static inline uint32_t get_last_error(const X86Context* ctx) {
    return ctx->fs_base ? mem_r32(ctx->fs_base + 0x34u) : 0u;
}

// ---- Guest string helpers ----
static inline std::string read_guest_cstr(uint32_t va, size_t max_len = 4096) {
    if (!va) return {};
    std::string out;
    for (size_t i = 0; i < max_len; ++i) {
        char c = static_cast<char>(g_mem[va + i]);
        if (c == '\0') break;
        out.push_back(c);
    }
    return out;
}

static inline std::string read_guest_wstr_utf8(uint32_t va, size_t max_chars = 4096) {
    if (!va) return {};
    std::string out;
    for (size_t i = 0; i < max_chars; ++i) {
        uint16_t ch = mem_r16(va + static_cast<uint32_t>(i * 2u));
        if (ch == 0) break;
        if (ch < 0x80) {
            out.push_back(static_cast<char>(ch));
        } else if (ch < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (ch >> 6)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (ch >> 12)));
            out.push_back(static_cast<char>(0x80 | ((ch >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (ch & 0x3F)));
        }
    }
    return out;
}

static inline uint32_t write_guest_cstr(uint32_t dst_va, uint32_t cap, const std::string& s) {
    if (!dst_va || cap == 0) return 0;
    uint32_t n = static_cast<uint32_t>(std::min<size_t>(s.size(), cap - 1));
    if (n > 0) std::memcpy(g_mem + dst_va, s.data(), n);
    g_mem[dst_va + n] = 0;
    return n;
}

static inline uint32_t write_guest_wstr(uint32_t dst_va, uint32_t cap_chars, const std::string& utf8) {
    if (!dst_va || cap_chars == 0) return 0;
    uint32_t out_i = 0;
    for (size_t i = 0; i < utf8.size() && out_i + 1 < cap_chars; ) {
        uint8_t b = static_cast<uint8_t>(utf8[i]);
        uint16_t cp = b;
        if (b < 0x80) { i += 1; }
        else if ((b & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = static_cast<uint16_t>(((b & 0x1F) << 6) | (utf8[i + 1] & 0x3F));
            i += 2;
        } else if ((b & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = static_cast<uint16_t>(((b & 0x0F) << 12) | ((utf8[i + 1] & 0x3F) << 6) | (utf8[i + 2] & 0x3F));
            i += 3;
        } else {
            i += 1;
        }
        mem_w16(dst_va + out_i * 2u, cp);
        out_i++;
    }
    mem_w16(dst_va + out_i * 2u, 0);
    return out_i;
}

// ---- Unified Win32 Handle Table ----
enum class HandleKind {
    File,
    Event,
    Mutex,
    Semaphore,
    Thread,
    Find,
    RegKey,
    CryptProv,
    CryptHash,
    Pipe,
};

struct WaitableState {
    std::mutex mtx;
    std::condition_variable cv;
};

struct WinHandle {
    HandleKind kind;

    // File / Pipe
    int fd = -1;
    std::string path;

    ~WinHandle() {
        if (fd > 2) {
            ::close(fd);
            fd = -1;
        }
    }

    // Event / Mutex / Semaphore / Thread wait state
    bool manual_reset = false;
    bool signaled = false;
    int32_t sem_count = 0;
    int32_t sem_max = 0;
    uint32_t mutex_owner_tid = 0;
    int32_t mutex_recursion = 0;
    std::string name;
    std::mutex mtx;
    std::condition_variable cv;
    std::atomic<uint32_t> multi_waiters{0};

    // Thread
    uint32_t tid = 0;
    uint32_t exit_code = 259u; // STILL_ACTIVE
    int32_t priority = 0;      // Win32 THREAD_PRIORITY_*
    bool suspended = false;
    pthread_t pth{};
    bool has_pthread = false;

    // FindFirstFile / FindNextFile
    std::vector<std::string> find_entries;
    std::string find_dir;
    size_t find_index = 0;

    // Registry key path
    std::string reg_path;

    // Crypto hash buffer
    uint32_t hash_alg = 0;
    std::vector<uint8_t> hash_data;
};

class HandleTable {
public:
    static HandleTable& instance() {
        static HandleTable inst;
        return inst;
    }

    uint32_t alloc(std::shared_ptr<WinHandle> h) {
        std::lock_guard<std::mutex> lk(mtx_);
        uint32_t id = next_handle_;
        next_handle_ += 4u;
        handles_[id] = std::move(h);
        return id;
    }

    std::shared_ptr<WinHandle> get(uint32_t h) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = handles_.find(h);
        return (it != handles_.end()) ? it->second : nullptr;
    }

    uint32_t duplicate(uint32_t h) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = handles_.find(h);
        if (it == handles_.end()) return 0;
        uint32_t nid = next_handle_;
        next_handle_ += 4u;
        handles_[nid] = it->second;
        return nid;
    }

    bool close(uint32_t h);

    std::shared_ptr<WinHandle> find_named(HandleKind kind, const std::string& name) {
        if (name.empty()) return nullptr;
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& [_, obj] : handles_) {
            if (obj->kind == kind && obj->name == name) return obj;
        }
        return nullptr;
    }

    template <typename Factory>
    uint32_t find_or_create_named(HandleKind kind, const std::string& name, Factory&& make_obj, bool& out_existed) {
        std::lock_guard<std::mutex> lk(mtx_);
        out_existed = false;
        if (!name.empty()) {
            for (const auto& [_, obj] : handles_) {
                if (obj->kind == kind && obj->name == name) {
                    out_existed = true;
                    uint32_t id = next_handle_;
                    next_handle_ += 4u;
                    handles_[id] = obj;
                    return id;
                }
            }
        }
        auto h = make_obj();
        uint32_t id = next_handle_;
        next_handle_ += 4u;
        handles_[id] = std::move(h);
        return id;
    }

    // Global wait notification broker (wakes any thread blocked in WaitForSingleObject/WaitForMultipleObjects)
    std::mutex& wait_mutex() { return wait_mtx_; }
    std::condition_variable& wait_cv() { return wait_cv_; }
    void notify_all() { wait_cv_.notify_all(); }

private:
    std::mutex mtx_;
    std::unordered_map<uint32_t, std::shared_ptr<WinHandle>> handles_;
    uint32_t next_handle_ = 0x00001000u;

    std::mutex wait_mtx_;
    std::condition_variable wait_cv_;
};

// Wake any WaitForMultipleObjects waiters after releasing h.mtx (strict lock order: wait_mtx -> h.mtx).
// seq_cst fence prevents ARM64 Store-Load reordering between signaled=true and multi_waiters load.
inline void notify_handle_multi_waiters(const WinHandle& h) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (h.multi_waiters.load(std::memory_order_seq_cst) > 0) {
        std::lock_guard<std::mutex> lk(HandleTable::instance().wait_mutex());
        HandleTable::instance().notify_all();
    }
}

extern thread_local X86Context* g_crash_ctx;

// Registration entry points for each subsystem
void register_kernel32();
void register_user32_gdi();
void register_advapi_shell_com();
void register_winmm_net();
void register_d3d9();
void prewarm_d3d9_metal();
void shutdown_d3d9_metal();
void register_audio();
void install_audio_hooks();
void prewarm_audio();
void shutdown_audio();
void register_input();
uint32_t wait_win32_objects(const std::vector<std::shared_ptr<WinHandle>>& objs, bool wait_all, uint32_t timeout_ms, uint32_t cur_tid);

struct DisplayModeInfo {
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t refresh_hz = 60;
};

void* get_sdl_window_for_hwnd(uint32_t hwnd);
void pump_platform_events();
bool is_app_focused();
int32_t consume_mouse_wheel_delta();
DisplayModeInfo get_native_desktop_mode();
std::vector<DisplayModeInfo> get_native_display_modes();
void request_d3d9_frame_inspect();
void request_d3d9_perf_report();
void record_frame_pacer_sleep_ns(uint64_t ns);
void register_current_thread_label(const std::string& label);
void register_thread_label_for_tid(uint64_t mach_tid, const std::string& label);

}  // namespace bp::win32
