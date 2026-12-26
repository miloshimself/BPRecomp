#include "win32_common.h"

#include <SDL3/SDL.h>
#include <pthread.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <mutex>
#include <set>
#include <unordered_map>

namespace bp::win32 {

namespace {

struct WinMsg {
    uint32_t hwnd = 0;
    uint32_t msg = 0;
    uint32_t wparam = 0;
    uint32_t lparam = 0;
    uint32_t time = 0;
    int32_t pt_x = 0;
    int32_t pt_y = 0;
};

struct WindowInfo {
    uint32_t hwnd = 0;
    uint32_t wndproc_va = 0;
    uint32_t style = 0;
    uint32_t exstyle = 0;
    uint32_t user_data = 0;
    int32_t width = 1280;
    int32_t height = 720;
    std::string class_name;
    std::string title;
    SDL_Window* sdl_win = nullptr;
};

std::mutex g_ui_mtx;
std::unordered_map<std::string, uint32_t> g_class_wndproc;
std::unordered_map<uint32_t, std::string> g_atom_to_class;
uint32_t g_next_atom = 0xC001u;
std::unordered_map<uint32_t, WindowInfo> g_windows;
std::deque<WinMsg> g_msg_queue;
uint32_t g_next_hwnd = 0x00010010u;
uint32_t g_main_hwnd = 0;
bool g_sdl_ready = false;
std::atomic<bool> g_app_focused{true};
std::atomic<int32_t> g_cursor_show_count{0};
std::atomic<bool> g_cursor_is_null{false};
std::atomic<uint32_t> g_current_hcursor{0x00010002u};
std::atomic<int32_t> g_mouse_wheel_accum{0};

void push_win_msg_locked(const WinMsg& m) {
    if (m.msg == 0x0200u && !g_msg_queue.empty() && g_msg_queue.back().msg == 0x0200u) {
        g_msg_queue.back() = m; // Coalesce consecutive WM_MOUSEMOVE
        return;
    }
    if (g_msg_queue.size() >= 2048) g_msg_queue.pop_front();
    g_msg_queue.push_back(m);
}

uint32_t sdl_scancode_to_vk(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return 0x41u + static_cast<uint32_t>(sc - SDL_SCANCODE_A);
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return 0x31u + static_cast<uint32_t>(sc - SDL_SCANCODE_1);
    if (sc == SDL_SCANCODE_0) return 0x30u;
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return 0x70u + static_cast<uint32_t>(sc - SDL_SCANCODE_F1);
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) return 0x61u + static_cast<uint32_t>(sc - SDL_SCANCODE_KP_1);
    switch (sc) {
        case SDL_SCANCODE_KP_0:       return 0x60u; // VK_NUMPAD0
        case SDL_SCANCODE_KP_MULTIPLY:return 0x6Au;
        case SDL_SCANCODE_KP_PLUS:    return 0x6Bu;
        case SDL_SCANCODE_KP_MINUS:   return 0x6Du;
        case SDL_SCANCODE_KP_PERIOD:  return 0x6Eu;
        case SDL_SCANCODE_KP_DIVIDE:  return 0x6Fu;
        case SDL_SCANCODE_CAPSLOCK:   return 0x14u; // VK_CAPITAL
        case SDL_SCANCODE_LGUI:       return 0x5Bu; // VK_LWIN
        case SDL_SCANCODE_RGUI:       return 0x5Cu; // VK_RWIN
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return 0x0Du; // VK_RETURN
        case SDL_SCANCODE_ESCAPE:     return 0x1Bu; // VK_ESCAPE
        case SDL_SCANCODE_BACKSPACE:  return 0x08u; // VK_BACK
        case SDL_SCANCODE_TAB:        return 0x09u; // VK_TAB
        case SDL_SCANCODE_SPACE:      return 0x20u; // VK_SPACE
        case SDL_SCANCODE_LEFT:       return 0x25u; // VK_LEFT
        case SDL_SCANCODE_UP:         return 0x26u; // VK_UP
        case SDL_SCANCODE_RIGHT:      return 0x27u; // VK_RIGHT
        case SDL_SCANCODE_DOWN:       return 0x28u; // VK_DOWN
        case SDL_SCANCODE_INSERT:     return 0x2Du; // VK_INSERT
        case SDL_SCANCODE_DELETE:     return 0x2Eu; // VK_DELETE
        case SDL_SCANCODE_HOME:       return 0x24u; // VK_HOME
        case SDL_SCANCODE_END:        return 0x23u; // VK_END
        case SDL_SCANCODE_PAGEUP:     return 0x21u; // VK_PRIOR
        case SDL_SCANCODE_PAGEDOWN:   return 0x22u; // VK_NEXT
        case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10u; // VK_SHIFT
        case SDL_SCANCODE_LCTRL:  case SDL_SCANCODE_RCTRL:  return 0x11u; // VK_CONTROL
        case SDL_SCANCODE_LALT:   case SDL_SCANCODE_RALT:   return 0x12u; // VK_MENU
        case SDL_SCANCODE_MINUS:      return 0xBDu; // VK_OEM_MINUS
        case SDL_SCANCODE_EQUALS:     return 0xBBu; // VK_OEM_PLUS
        case SDL_SCANCODE_PERIOD:     return 0xBEu; // VK_OEM_PERIOD
        case SDL_SCANCODE_COMMA:      return 0xBCu; // VK_OEM_COMMA
        case SDL_SCANCODE_SLASH:      return 0xBFu; // VK_OEM_2
        case SDL_SCANCODE_SEMICOLON:  return 0xBAu; // VK_OEM_1
        case SDL_SCANCODE_APOSTROPHE: return 0xDEu; // VK_OEM_7
        case SDL_SCANCODE_GRAVE:      return 0xC0u; // VK_OEM_3
        case SDL_SCANCODE_LEFTBRACKET:return 0xDBu; // VK_OEM_4
        case SDL_SCANCODE_BACKSLASH:  return 0xDCu; // VK_OEM_5
        case SDL_SCANCODE_RIGHTBRACKET:return 0xDDu;// VK_OEM_6
        case SDL_SCANCODE_NONUSBACKSLASH:return 0xE2u; // VK_OEM_102
        default: return 0u;
    }
}

uint32_t current_mk_flags() {
    SDL_MouseButtonFlags b = SDL_GetMouseState(nullptr, nullptr);
    uint32_t mk = 0;
    if (b & SDL_BUTTON_LMASK) mk |= 0x0001u;
    if (b & SDL_BUTTON_RMASK) mk |= 0x0002u;
    if (b & SDL_BUTTON_MMASK) mk |= 0x0010u;
    return mk;
}
bool g_display_modes_cached = false;
DisplayModeInfo g_native_desktop{1920, 1200, 60};
float g_native_scale = 1.0f;
std::vector<DisplayModeInfo> g_native_modes;

void sync_window_size_cache(WindowInfo& wi) {
    if (wi.sdl_win && pthread_main_np()) {
        int sw = 0, sh = 0;
        if (SDL_GetWindowSize(wi.sdl_win, &sw, &sh) && sw > 0 && sh > 0) {
            wi.width = sw;
            wi.height = sh;
        }
    }
}

void init_display_modes_locked() {
    if (g_display_modes_cached) return;
    if (!g_sdl_ready && pthread_main_np()) {
        SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK | SDL_INIT_HAPTIC);
        g_sdl_ready = true;
    }

    uint32_t native_w = 1920, native_h = 1200;
    uint32_t logical_w = 1920, logical_h = 1200;
    uint32_t panel_hz = 60;
    float density = 1.0f;
    std::set<std::pair<uint32_t, uint32_t>> uniq;

    if (g_sdl_ready) {
        SDL_DisplayID did = SDL_GetPrimaryDisplay();
        if (did) {
            const SDL_DisplayMode* dm = SDL_GetDesktopDisplayMode(did);
            if (dm && dm->w > 0 && dm->h > 0) {
                density = (dm->pixel_density > 0.5f) ? dm->pixel_density : 1.0f;
                logical_w = static_cast<uint32_t>(dm->w);
                logical_h = static_cast<uint32_t>(dm->h);
                native_w = static_cast<uint32_t>(std::lround(dm->w * density));
                native_h = static_cast<uint32_t>(std::lround(dm->h * density));
                if (dm->refresh_rate >= 30.0f) {
                    panel_hz = static_cast<uint32_t>(std::lround(dm->refresh_rate));
                }
                uniq.insert({native_w, native_h});
                if (logical_w >= 640 && logical_h >= 480) {
                    uniq.insert({logical_w, logical_h});
                }
            }
            int mode_count = 0;
            SDL_DisplayMode** modes = SDL_GetFullscreenDisplayModes(did, &mode_count);
            if (modes) {
                for (int i = 0; i < mode_count; ++i) {
                    const SDL_DisplayMode* m = modes[i];
                    if (!m || m->w <= 0 || m->h <= 0) continue;
                    float pd = (m->pixel_density > 0.5f) ? m->pixel_density : 1.0f;
                    uint32_t pw = static_cast<uint32_t>(std::lround(m->w * pd));
                    uint32_t ph = static_cast<uint32_t>(std::lround(m->h * pd));
                    if (pw >= 640 && ph >= 480 && pw <= native_w && ph <= native_h) {
                        uniq.insert({pw, ph});
                    }
                    // Also include 1x scaled dimensions for crisp half-Retina options
                    uint32_t lw = static_cast<uint32_t>(m->w);
                    uint32_t lh = static_cast<uint32_t>(m->h);
                    if (lw >= 640 && lh >= 480 && lw <= native_w && lh <= native_h) {
                        uniq.insert({lw, lh});
                    }
                }
                SDL_free(modes);
            }
        }
    }

    static const std::pair<uint32_t, uint32_t> kCommonModes[] = {
        {640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 800},
        {1366, 768}, {1440, 900}, {1600, 900}, {1680, 1050}, {1920, 1080},
        {1920, 1200}, {2560, 1440}, {2560, 1600}, {3840, 2160}
    };
    for (const auto& cm : kCommonModes) {
        if ((cm.first <= native_w && cm.second <= native_h) || (cm.first <= 1280 && cm.second <= 720)) {
            uniq.insert(cm);
        }
    }
    uniq.insert({native_w, native_h});

    g_native_desktop = DisplayModeInfo{native_w, native_h, 60u};
    g_native_scale = density;
    g_native_modes.clear();
    g_native_modes.reserve(uniq.size());
    for (const auto& p : uniq) {
        g_native_modes.push_back(DisplayModeInfo{p.first, p.second, 60u});
    }
    g_display_modes_cached = true;
    std::fprintf(stderr, "[DISPLAY] Native display: %ux%u px (logical %ux%u pt, %.1fx Retina, %uHz panel) -> %zu modes available\n",
                 native_w, native_h, logical_w, logical_h, density, panel_hz, g_native_modes.size());
}

void sync_sdl_cursor_visibility() {
    if (!g_sdl_ready || !pthread_main_np()) return;
    bool should_hide = g_app_focused.load(std::memory_order_relaxed) &&
                       (g_cursor_show_count.load(std::memory_order_relaxed) < 0 ||
                        g_cursor_is_null.load(std::memory_order_relaxed));
    if (should_hide) {
        SDL_HideCursor();
    } else {
        SDL_ShowCursor();
    }
}

void ensure_sdl() {
    if (!g_sdl_ready) {
        SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK | SDL_INIT_HAPTIC);
        g_sdl_ready = true;
    }
}

void pump_sdl_events() {
    if (!g_sdl_ready || !pthread_main_np()) return;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        WinMsg m{};
        m.hwnd = g_main_hwnd;
        switch (ev.type) {
            case SDL_EVENT_QUIT:
                m.msg = 0x0012u; // WM_QUIT
                g_msg_queue.push_back(m);
                break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                m.msg = 0x0010u; // WM_CLOSE
                g_msg_queue.push_back(m);
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                g_app_focused.store(true, std::memory_order_relaxed);
                sync_sdl_cursor_visibility();
                m.msg = 0x001Cu; // WM_ACTIVATEAPP
                m.wparam = 1u;
                g_msg_queue.push_back(m);
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                // Keep Burnout's WM_ACTIVATEAPP active so RWAC audio clock stays locked
                // to running video/gameplay (CoreAudio smoothly mutes output while unfocused,
                // and input_sdl ignores background events).
                g_app_focused.store(false, std::memory_order_relaxed);
                g_mouse_wheel_accum.store(0, std::memory_order_relaxed);
                sync_sdl_cursor_visibility();
                break;
            case SDL_EVENT_WINDOW_MOUSE_ENTER:
                sync_sdl_cursor_visibility();
                break;
            case SDL_EVENT_WINDOW_MOUSE_LEAVE:
                SDL_ShowCursor();
                break;
            case SDL_EVENT_WINDOW_RESIZED:
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
            case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: {
                auto it = g_windows.find(g_main_hwnd);
                if (it != g_windows.end()) sync_window_size_cache(it->second);
                sync_sdl_cursor_visibility();
                break;
            }
            case SDL_EVENT_KEY_DOWN: {
                SDL_Keymod mod = ev.key.mod;
                // Native macOS shortcuts: Cmd+F or Alt+Enter toggles fullscreen; Cmd+Q quits cleanly
                if (!ev.key.repeat &&
                    (((mod & SDL_KMOD_GUI) && ev.key.key == SDLK_F) ||
                     ((mod & SDL_KMOD_ALT) && ev.key.key == SDLK_RETURN))) {
                    auto it = g_windows.find(g_main_hwnd);
                    if (it != g_windows.end() && it->second.sdl_win) {
                        bool is_fs = (SDL_GetWindowFlags(it->second.sdl_win) & SDL_WINDOW_FULLSCREEN) != 0;
                        SDL_SetWindowFullscreen(it->second.sdl_win, !is_fs);
                    }
                    break;
                }
                if (!ev.key.repeat &&
                    (mod & SDL_KMOD_GUI) && (mod & SDL_KMOD_SHIFT) && ev.key.key == SDLK_D) {
                    request_d3d9_frame_inspect();
                    break;
                }
                if (!ev.key.repeat &&
                    (mod & SDL_KMOD_GUI) && (mod & SDL_KMOD_SHIFT) && ev.key.key == SDLK_P) {
                    request_d3d9_perf_report();
                    break;
                }
                if ((mod & SDL_KMOD_GUI) && ev.key.key == SDLK_Q) {
                    m.msg = 0x0012u; // WM_QUIT
                    g_msg_queue.push_back(m);
                    break;
                }
                uint32_t vk = sdl_scancode_to_vk(ev.key.scancode);
                if (vk != 0) {
                    m.msg = 0x0100u; // WM_KEYDOWN
                    m.wparam = vk;
                    push_win_msg_locked(m);
                    // Control keys that Win32 TranslateMessage converts to WM_CHAR
                    if (vk == 0x08u || vk == 0x0Du || vk == 0x1Bu || vk == 0x09u) {
                        WinMsg cm = m;
                        cm.msg = 0x0102u; // WM_CHAR
                        cm.wparam = vk;
                        push_win_msg_locked(cm);
                    }
                }
                break;
            }
            case SDL_EVENT_KEY_UP: {
                uint32_t vk = sdl_scancode_to_vk(ev.key.scancode);
                if (vk != 0) {
                    m.msg = 0x0101u; // WM_KEYUP
                    m.wparam = vk;
                    push_win_msg_locked(m);
                }
                break;
            }
            case SDL_EVENT_TEXT_INPUT: {
                if (ev.text.text && is_app_focused()) {
                    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(ev.text.text); *p; ++p) {
                        if (*p >= 0x20u && *p < 0x7Fu) {
                            WinMsg cm = m;
                            cm.msg = 0x0102u; // WM_CHAR
                            cm.wparam = static_cast<uint32_t>(*p);
                            push_win_msg_locked(cm);
                        }
                    }
                }
                break;
            }
            case SDL_EVENT_MOUSE_MOTION: {
                int32_t mx = static_cast<int32_t>(ev.motion.x);
                int32_t my = static_cast<int32_t>(ev.motion.y);
                m.msg = 0x0200u; // WM_MOUSEMOVE
                m.wparam = current_mk_flags();
                m.lparam = (static_cast<uint32_t>(my & 0xFFFF) << 16) | static_cast<uint32_t>(mx & 0xFFFF);
                m.pt_x = mx; m.pt_y = my;
                push_win_msg_locked(m);
                break;
            }
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP: {
                bool down = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                int32_t mx = static_cast<int32_t>(ev.button.x);
                int32_t my = static_cast<int32_t>(ev.button.y);
                if (ev.button.button == SDL_BUTTON_LEFT)        m.msg = down ? 0x0201u : 0x0202u;
                else if (ev.button.button == SDL_BUTTON_RIGHT)  m.msg = down ? 0x0204u : 0x0205u;
                else if (ev.button.button == SDL_BUTTON_MIDDLE) m.msg = down ? 0x0207u : 0x0208u;
                else break;
                m.wparam = current_mk_flags();
                m.lparam = (static_cast<uint32_t>(my & 0xFFFF) << 16) | static_cast<uint32_t>(mx & 0xFFFF);
                m.pt_x = mx; m.pt_y = my;
                push_win_msg_locked(m);
                break;
            }
            case SDL_EVENT_MOUSE_WHEEL: {
                if (!is_app_focused()) break;
                int32_t delta = static_cast<int32_t>(std::lround(ev.wheel.y * 120.0f));
                if (delta != 0) {
                    g_mouse_wheel_accum.fetch_add(delta, std::memory_order_relaxed);
                    float mx = 0, my = 0;
                    SDL_GetMouseState(&mx, &my);
                    m.msg = 0x020Au; // WM_MOUSEWHEEL
                    m.wparam = (static_cast<uint32_t>(static_cast<int16_t>(delta)) << 16) | current_mk_flags();
                    m.lparam = (static_cast<uint32_t>(static_cast<int32_t>(my) & 0xFFFF) << 16) |
                               static_cast<uint32_t>(static_cast<int32_t>(mx) & 0xFFFF);
                    push_win_msg_locked(m);
                }
                break;
            }
            case SDL_EVENT_GAMEPAD_ADDED:
            case SDL_EVENT_GAMEPAD_REMOVED:
            case SDL_EVENT_JOYSTICK_ADDED:
            case SDL_EVENT_JOYSTICK_REMOVED: {
                m.msg = 0x0219u; // WM_DEVICECHANGE
                m.wparam = 0x0007u; // DBT_DEVNODES_CHANGED
                push_win_msg_locked(m);
                break;
            }
            default:
                break;
        }
    }
}

uint32_t call_wndproc(X86Context* ctx, uint32_t wndproc_va, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!wndproc_va || wndproc_va < 0x00400000u) return 0;
    // Save callee-saved registers & invoke guest stdcall WndProc(hwnd, msg, wp, lp)
    X86Context sub = *ctx;
    push32(&sub, lp);
    push32(&sub, wp);
    push32(&sub, msg);
    push32(&sub, hwnd);
    push32(&sub, 0x00000000u);
    Dispatch::instance().call_va(&sub, wndproc_va);
    return sub.eax;
}

// Guest cdecl wsprintfA formatter (LP64-safe, supports %I64, %*, width/precision on %s, 1024-char Win32 cap)
uint32_t format_wsprintf_a(X86Context* c, uint32_t dst_va, uint32_t fmt_va, uint32_t first_arg_idx) {
    std::string fmt = read_guest_cstr(fmt_va);
    std::string out;
    uint32_t ai = first_arg_idx;
    for (size_t i = 0; i < fmt.size() && out.size() < 1024u; ++i) {
        if (fmt[i] != '%' || i + 1 >= fmt.size()) {
            out.push_back(fmt[i]);
            continue;
        }
        if (fmt[i + 1] == '%') { out.push_back('%'); ++i; continue; }
        std::string spec = "%";
        bool is_64 = false;
        ++i;
        while (i < fmt.size() && std::strchr("-+ #0123456789.*", fmt[i])) {
            if (fmt[i] == '*') {
                spec += std::to_string(static_cast<int32_t>(stack_arg(c, ai++)));
                ++i;
            } else {
                spec.push_back(fmt[i++]);
            }
        }
        // Parse Win32 length modifiers (l, h, I64, I32, ll)
        if (i + 2 < fmt.size() && fmt[i] == 'I' && fmt[i + 1] == '6' && fmt[i + 2] == '4') {
            is_64 = true; i += 3;
        } else if (i + 2 < fmt.size() && fmt[i] == 'I' && fmt[i + 1] == '3' && fmt[i + 2] == '2') {
            i += 3;
        } else if (i + 1 < fmt.size() && fmt[i] == 'l' && fmt[i + 1] == 'l') {
            is_64 = true; i += 2;
        } else if (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h' || fmt[i] == 'I')) {
            ++i;
        }
        if (i >= fmt.size()) break;
        char conv = fmt[i];
        char tmp[1040];
        if (conv == 's' || conv == 'S') {
            uint32_t v = stack_arg(c, ai++);
            std::string s = read_guest_cstr(v);
            spec.push_back('s');
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), s.c_str());
            out += tmp;
        } else if (conv == 'c' || conv == 'C') {
            uint32_t v = stack_arg(c, ai++);
            out.push_back(static_cast<char>(v & 0xFFu));
        } else if (conv == 'd' || conv == 'i') {
            if (is_64) {
                uint64_t lo = stack_arg(c, ai++);
                uint64_t hi = stack_arg(c, ai++);
                spec += "ll"; spec.push_back(conv);
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), static_cast<long long>(lo | (hi << 32)));
            } else {
                spec.push_back(conv);
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), static_cast<int32_t>(stack_arg(c, ai++)));
            }
            out += tmp;
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            if (is_64) {
                uint64_t lo = stack_arg(c, ai++);
                uint64_t hi = stack_arg(c, ai++);
                spec += "ll"; spec.push_back(conv);
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), static_cast<unsigned long long>(lo | (hi << 32)));
            } else {
                spec.push_back(conv);
                std::snprintf(tmp, sizeof(tmp), spec.c_str(), stack_arg(c, ai++));
            }
            out += tmp;
        } else if (conv == 'p') {
            spec.push_back('p');
            std::snprintf(tmp, sizeof(tmp), spec.c_str(), reinterpret_cast<void*>(static_cast<uintptr_t>(stack_arg(c, ai++))));
            out += tmp;
        } else {
            spec.push_back(conv);
            out += spec;
        }
    }
    if (out.size() > 1024u) out.resize(1024u);
    if (dst_va) {
        std::memcpy(g_mem + dst_va, out.data(), out.size());
        g_mem[dst_va + out.size()] = 0;
    }
    return static_cast<uint32_t>(out.size());
}

}  // namespace

void* get_sdl_window_for_hwnd(uint32_t hwnd) {
    std::lock_guard<std::mutex> lk(g_ui_mtx);
    auto it = g_windows.find(hwnd ? hwnd : g_main_hwnd);
    if (it != g_windows.end() && it->second.sdl_win) return it->second.sdl_win;
    for (auto& [_, w] : g_windows) {
        if (w.sdl_win) return w.sdl_win;
    }
    return nullptr;
}

void pump_platform_events() {
    std::lock_guard<std::mutex> lk(g_ui_mtx);
    pump_sdl_events();
}

bool is_app_focused() {
    return g_app_focused.load(std::memory_order_relaxed);
}

int32_t consume_mouse_wheel_delta() {
    return g_mouse_wheel_accum.exchange(0, std::memory_order_relaxed);
}

DisplayModeInfo get_native_desktop_mode() {
    std::lock_guard<std::mutex> lk(g_ui_mtx);
    init_display_modes_locked();
    return g_native_desktop;
}

std::vector<DisplayModeInfo> get_native_display_modes() {
    std::lock_guard<std::mutex> lk(g_ui_mtx);
    init_display_modes_locked();
    return g_native_modes;
}

SDL_Window* get_main_sdl_window() {
    std::lock_guard<std::mutex> lk(g_ui_mtx);
    auto it = g_windows.find(g_main_hwnd);
    return (it != g_windows.end()) ? it->second.sdl_win : nullptr;
}

void register_user32_gdi() {
    auto& d = Dispatch::instance();
    auto u = [&](const char* name, auto&& h) { d.register_import("USER32.dll", name, std::forward<decltype(h)>(h)); };
    auto g = [&](const char* name, auto&& h) { d.register_import("GDI32.dll", name, std::forward<decltype(h)>(h)); };

    u("RegisterClassA", [](X86Context* c) {
        uint32_t wc = stack_arg(c, 0);
        uint32_t atom = 0xC001u;
        if (wc) {
            uint32_t proc = mem_r32(wc + 4);
            std::string cls = read_guest_cstr(mem_r32(wc + 36));
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            g_class_wndproc[cls] = proc;
            atom = g_next_atom++;
            g_atom_to_class[atom] = cls;
        }
        ret_stdcall(c, 1, atom);
    });
    u("RegisterClassExA", [](X86Context* c) {
        uint32_t wc = stack_arg(c, 0);
        uint32_t atom = 0xC002u;
        if (wc) {
            uint32_t proc = mem_r32(wc + 8);
            std::string cls = read_guest_cstr(mem_r32(wc + 40));
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            g_class_wndproc[cls] = proc;
            atom = g_next_atom++;
            g_atom_to_class[atom] = cls;
        }
        ret_stdcall(c, 1, atom);
    });
    u("UnregisterClassA", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    u("GetClassInfoExA", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    u("CreateWindowExA", [](X86Context* c) {
        uint32_t ex = stack_arg(c, 0);
        uint32_t cls_arg = stack_arg(c, 1);
        std::string cls = (cls_arg > 0xFFFFu) ? read_guest_cstr(cls_arg) : "";
        std::string title = read_guest_cstr(stack_arg(c, 2));
        uint32_t style = stack_arg(c, 3);
        int32_t w = static_cast<int32_t>(stack_arg(c, 6));
        int32_t h = static_cast<int32_t>(stack_arg(c, 7));
        if (w <= 0 || w == static_cast<int32_t>(0x80000000u)) w = 1280;
        if (h <= 0 || h == static_cast<int32_t>(0x80000000u)) h = 720;

        WindowInfo wi;
        wi.style = style;
        wi.exstyle = ex;
        wi.width = w;
        wi.height = h;
        wi.title = title.empty() ? "Burnout Paradise: The Ultimate Box" : title;
        {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            if (cls.empty()) {
                auto ait = g_atom_to_class.find(cls_arg);
                cls = (ait != g_atom_to_class.end()) ? ait->second : "ATOM";
            }
            wi.class_name = cls;
            ensure_sdl();
            init_display_modes_locked();
            wi.hwnd = g_next_hwnd++;
            wi.wndproc_va = g_class_wndproc[cls];
            if (g_main_hwnd == 0) {
                SDL_WindowFlags wflags = SDL_WINDOW_METAL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
                bool start_fullscreen = (std::getenv("BP_WINDOWED") == nullptr);
                if (start_fullscreen) wflags |= SDL_WINDOW_FULLSCREEN;
                // Convert requested physical pixels to logical window points for windowed mode
                int win_w = static_cast<int>(std::lround(w / std::max(1.0f, g_native_scale)));
                int win_h = static_cast<int>(std::lround(h / std::max(1.0f, g_native_scale)));
                win_w = std::max(640, win_w);
                win_h = std::max(480, win_h);
                wi.sdl_win = SDL_CreateWindow(wi.title.c_str(), win_w, win_h, wflags);
                if (wi.sdl_win) SDL_StartTextInput(wi.sdl_win);
                sync_window_size_cache(wi);
                g_main_hwnd = wi.hwnd;
            }
            g_windows[wi.hwnd] = wi;
        }
        std::fprintf(stderr, "[USER32] CreateWindowExA('%s', '%s', %dx%d) -> HWND 0x%08X\n",
                     cls.c_str(), wi.title.c_str(), w, h, wi.hwnd);
        if (wi.wndproc_va) {
            call_wndproc(c, wi.wndproc_va, wi.hwnd, 0x0001u /*WM_CREATE*/, 0, 0);
            call_wndproc(c, wi.wndproc_va, wi.hwnd, 0x001Cu /*WM_ACTIVATEAPP*/, 1, 0);
            call_wndproc(c, wi.wndproc_va, wi.hwnd, 0x0006u /*WM_ACTIVATE*/, 1, 0);
        }
        ret_stdcall(c, 12, wi.hwnd);
    });
    u("DestroyWindow", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end()) {
            if (it->second.sdl_win && pthread_main_np()) SDL_DestroyWindow(it->second.sdl_win);
            g_windows.erase(it);
        }
        if (hwnd == g_main_hwnd) g_main_hwnd = 0;
        ret_stdcall(c, 1, 1);
    });
    u("IsWindow", [](X86Context* c) {
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        ret_stdcall(c, 1, g_windows.count(stack_arg(c, 0)) ? 1u : 0u);
    });
    u("ShowWindow", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        uint32_t cmd = stack_arg(c, 1);
        uint32_t wndproc = 0;
        {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            auto it = g_windows.find(hwnd);
            if (it != g_windows.end()) {
                wndproc = it->second.wndproc_va;
                if (cmd != 0 && it->second.sdl_win && pthread_main_np()) SDL_RaiseWindow(it->second.sdl_win);
            }
        }
        if (cmd != 0 && wndproc) {
            call_wndproc(c, wndproc, hwnd, 0x001Cu /*WM_ACTIVATEAPP*/, 1, 0);
        }
        ret_stdcall(c, 2, 1);
    });
    u("SetWindowPos", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        int32_t w = static_cast<int32_t>(stack_arg(c, 4)), h = static_cast<int32_t>(stack_arg(c, 5));
        uint32_t flags = stack_arg(c, 6);
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end() && !(flags & 1u) && w > 0 && h > 0) {
            if (it->second.sdl_win && pthread_main_np()) {
                bool is_fs = (SDL_GetWindowFlags(it->second.sdl_win) & SDL_WINDOW_FULLSCREEN) != 0;
                if (!is_fs) {
                    float scale = SDL_GetWindowDisplayScale(it->second.sdl_win);
                    if (scale < 1.0f) scale = 1.0f;
                    int pt_w = std::max(640, static_cast<int>(std::lround(w / scale)));
                    int pt_h = std::max(480, static_cast<int>(std::lround(h / scale)));
                    SDL_SetWindowSize(it->second.sdl_win, pt_w, pt_h);
                }
                sync_window_size_cache(it->second);
            } else {
                it->second.width = w; it->second.height = h;
            }
        }
        ret_stdcall(c, 7, 1);
    });
    u("MoveWindow", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        int32_t w = static_cast<int32_t>(stack_arg(c, 3)), h = static_cast<int32_t>(stack_arg(c, 4));
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end() && w > 0 && h > 0) {
            it->second.width = w; it->second.height = h;
        }
        ret_stdcall(c, 6, 1);
    });
    u("GetClientRect", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0), rect = stack_arg(c, 1);
        int32_t w = 1280, h = 720;
        {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            auto it = g_windows.find(hwnd);
            if (it != g_windows.end()) {
                w = it->second.width; h = it->second.height;
                if (it->second.sdl_win && pthread_main_np()) {
                    int sw = 0, sh = 0;
                    if (SDL_GetWindowSize(it->second.sdl_win, &sw, &sh) && sw > 0 && sh > 0) {
                        w = sw; h = sh;
                    }
                }
            }
        }
        if (rect) { mem_w32(rect + 0, 0); mem_w32(rect + 4, 0); mem_w32(rect + 8, w); mem_w32(rect + 12, h); }
        ret_stdcall(c, 2, 1);
    });
    u("AdjustWindowRect", [](X86Context* c) { ret_stdcall(c, 3, 1); });
    u("SetRect", [](X86Context* c) {
        uint32_t r = stack_arg(c, 0);
        if (r) {
            mem_w32(r + 0, stack_arg(c, 1)); mem_w32(r + 4, stack_arg(c, 2));
            mem_w32(r + 8, stack_arg(c, 3)); mem_w32(r + 12, stack_arg(c, 4));
        }
        ret_stdcall(c, 5, 1);
    });
    u("ClientToScreen", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    u("ScreenToClient", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    u("GetDesktopWindow", [](X86Context* c) { ret_stdcall(c, 0, 0x00010001u); });
    u("GetForegroundWindow", [](X86Context* c) { ret_stdcall(c, 0, g_main_hwnd ? g_main_hwnd : 0x00010001u); });
    u("GetFocus", [](X86Context* c) { ret_stdcall(c, 0, g_main_hwnd); });
    u("SetFocus", [](X86Context* c) { ret_stdcall(c, 1, g_main_hwnd); });
    u("LockSetForegroundWindow", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    u("GetParent", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    u("GetWindow", [](X86Context* c) { ret_stdcall(c, 2, 0); });
    u("GetDlgItem", [](X86Context* c) { ret_stdcall(c, 2, 0); });
    u("IsChild", [](X86Context* c) { ret_stdcall(c, 2, 0); });
    u("FindWindowA", [](X86Context* c) { ret_stdcall(c, 2, 0); });
    u("GetWindowLongA", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        int32_t idx = static_cast<int32_t>(stack_arg(c, 1));
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end()) {
            if (idx == -16) { ret_stdcall(c, 2, it->second.style); return; }
            if (idx == -20) { ret_stdcall(c, 2, it->second.exstyle); return; }
            if (idx == -4)  { ret_stdcall(c, 2, it->second.wndproc_va); return; }
            if (idx == -21) { ret_stdcall(c, 2, it->second.user_data); return; }
        }
        ret_stdcall(c, 2, 0);
    });
    u("SetWindowLongA", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        int32_t idx = static_cast<int32_t>(stack_arg(c, 1));
        uint32_t val = stack_arg(c, 2);
        uint32_t prev = 0;
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end()) {
            if (idx == -16) { prev = it->second.style; it->second.style = val; }
            else if (idx == -20) { prev = it->second.exstyle; it->second.exstyle = val; }
            else if (idx == -4)  { prev = it->second.wndproc_va; it->second.wndproc_va = val; }
            else if (idx == -21) { prev = it->second.user_data; it->second.user_data = val; }
        }
        ret_stdcall(c, 3, prev);
    });
    u("SetWindowTextA", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        std::string t = read_guest_cstr(stack_arg(c, 1));
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        auto it = g_windows.find(hwnd);
        if (it != g_windows.end()) {
            it->second.title = t;
            if (it->second.sdl_win && pthread_main_np()) SDL_SetWindowTitle(it->second.sdl_win, t.c_str());
        }
        ret_stdcall(c, 2, 1);
    });
    u("SetWindowTextW", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    u("GetWindowTextA", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0), buf = stack_arg(c, 1), cap = stack_arg(c, 2);
        std::string t = "Burnout Paradise";
        {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            auto it = g_windows.find(hwnd);
            if (it != g_windows.end()) t = it->second.title;
        }
        ret_stdcall(c, 3, write_guest_cstr(buf, cap, t));
    });
    u("GetWindowTextLengthA", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0);
        uint32_t len = 16;
        {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            auto it = g_windows.find(hwnd);
            if (it != g_windows.end()) len = static_cast<uint32_t>(it->second.title.size());
        }
        ret_stdcall(c, 1, len);
    });
    u("GetClassNameA", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0), buf = stack_arg(c, 1), cap = stack_arg(c, 2);
        std::string cls = "BurnoutParadiseWindowClass";
        {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            auto it = g_windows.find(hwnd);
            if (it != g_windows.end() && !it->second.class_name.empty()) cls = it->second.class_name;
        }
        ret_stdcall(c, 3, write_guest_cstr(buf, cap, cls));
    });

    // Message pump
    u("PeekMessageA", [](X86Context* c) {
        uint32_t msg_va = stack_arg(c, 0);
        uint32_t fmin = stack_arg(c, 2), fmax = stack_arg(c, 3);
        uint32_t rem = stack_arg(c, 4);
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        pump_sdl_events();
        if (g_msg_queue.empty()) { ret_stdcall(c, 5, 0); return; }
        auto it = g_msg_queue.begin();
        if (fmin != 0 || fmax != 0) {
            while (it != g_msg_queue.end() && (it->msg < fmin || (fmax != 0 && it->msg > fmax))) ++it;
            if (it == g_msg_queue.end()) { ret_stdcall(c, 5, 0); return; }
        }
        WinMsg m = *it;
        if (rem & 1u) g_msg_queue.erase(it);
        if (msg_va) {
            mem_w32(msg_va + 0, m.hwnd); mem_w32(msg_va + 4, m.msg);
            mem_w32(msg_va + 8, m.wparam); mem_w32(msg_va + 12, m.lparam);
            mem_w32(msg_va + 16, m.time); mem_w32(msg_va + 20, m.pt_x); mem_w32(msg_va + 24, m.pt_y);
        }
        ret_stdcall(c, 5, 1);
    });
    u("TranslateMessage", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    u("DispatchMessageA", [](X86Context* c) {
        uint32_t msg_va = stack_arg(c, 0);
        uint32_t res = 0;
        if (msg_va) {
            uint32_t hwnd = mem_r32(msg_va + 0), msg = mem_r32(msg_va + 4);
            uint32_t wp = mem_r32(msg_va + 8), lp = mem_r32(msg_va + 12);
            uint32_t proc = 0;
            {
                std::lock_guard<std::mutex> lk(g_ui_mtx);
                auto it = g_windows.find(hwnd);
                if (it != g_windows.end()) proc = it->second.wndproc_va;
            }
            if (proc) res = call_wndproc(c, proc, hwnd, msg, wp, lp);
        }
        ret_stdcall(c, 1, res);
    });
    u("SendMessageA", [](X86Context* c) {
        uint32_t hwnd = stack_arg(c, 0), msg = stack_arg(c, 1), wp = stack_arg(c, 2), lp = stack_arg(c, 3);
        uint32_t proc = 0;
        {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            auto it = g_windows.find(hwnd);
            if (it != g_windows.end()) proc = it->second.wndproc_va;
        }
        uint32_t res = proc ? call_wndproc(c, proc, hwnd, msg, wp, lp) : 0;
        ret_stdcall(c, 4, res);
    });
    u("CallWindowProcA", [](X86Context* c) {
        uint32_t res = call_wndproc(c, stack_arg(c, 0), stack_arg(c, 1), stack_arg(c, 2), stack_arg(c, 3), stack_arg(c, 4));
        ret_stdcall(c, 5, res);
    });
    u("DefWindowProcA", [](X86Context* c) { ret_stdcall(c, 4, 0); });
    u("PostQuitMessage", [](X86Context* c) {
        std::lock_guard<std::mutex> lk(g_ui_mtx);
        g_msg_queue.push_back(WinMsg{g_main_hwnd, 0x0012u, stack_arg(c, 0), 0, 0, 0, 0});
        ret_stdcall(c, 1, 0);
    });
    u("PostThreadMessageA", [](X86Context* c) { ret_stdcall(c, 4, 1); });
    u("RegisterWindowMessageA", [](X86Context* c) { ret_stdcall(c, 1, 0xC100u); });
    u("GetQueueStatus", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    u("MsgWaitForMultipleObjects", [](X86Context* c) {
        uint32_t cnt = stack_arg(c, 0), arr = stack_arg(c, 1);
        bool wait_all = stack_arg(c, 2) != 0;
        uint32_t ms = stack_arg(c, 3), wake_mask = stack_arg(c, 4);
        if (wake_mask != 0) {
            std::lock_guard<std::mutex> lk(g_ui_mtx);
            pump_sdl_events();
            if (!g_msg_queue.empty()) { ret_stdcall(c, 5, cnt); return; }
        }
        if (cnt > 0 && arr) {
            std::vector<std::shared_ptr<WinHandle>> objs;
            objs.reserve(std::min(cnt, 64u));
            for (uint32_t i = 0; i < cnt && i < 64u; ++i) {
                auto h = HandleTable::instance().get(mem_r32(arr + i * 4u));
                if (!h) { set_last_error(c, 6u); ret_stdcall(c, 5, 0xFFFFFFFFu); return; }
                objs.push_back(std::move(h));
            }
            uint32_t res = wait_win32_objects(objs, wait_all, ms, c->thread_id);
            ret_stdcall(c, 5, res);
            return;
        }
        if (ms > 0) usleep(std::min<uint32_t>(ms, 10u) * 1000u);
        ret_stdcall(c, 5, 0x102u); // WAIT_TIMEOUT
    });

    // Display, cursor, painting, misc
    u("EnumDisplaySettingsA", [](X86Context* c) {
        uint32_t mode = stack_arg(c, 1), dm = stack_arg(c, 2);
        auto desktop = get_native_desktop_mode();
        auto modes = get_native_display_modes();
        uint32_t w = desktop.width, h = desktop.height;
        if (mode == 0xFFFFFFFFu || mode == 0xFFFFFFFEu) {
            w = desktop.width; h = desktop.height;
        } else if (mode < modes.size()) {
            w = modes[mode].width; h = modes[mode].height;
        } else {
            ret_stdcall(c, 3, 0);
            return;
        }
        if (dm) {
            std::memset(g_mem + dm, 0, 156);
            mem_w16(dm + 36, 156);      // dmSize
            mem_w32(dm + 40, 0x5C0000u); // DM_BITSPERPEL | PELSWIDTH | PELSHEIGHT | DISPLAYFREQUENCY
            mem_w32(dm + 104, 32);
            mem_w32(dm + 108, w);
            mem_w32(dm + 112, h);
            mem_w32(dm + 120, 60);
        }
        ret_stdcall(c, 3, 1);
    });
    u("GetCursorPos", [](X86Context* c) {
        uint32_t pt = stack_arg(c, 0);
        float x = 0, y = 0;
        if (pthread_main_np()) SDL_GetMouseState(&x, &y);
        if (pt) { mem_w32(pt, static_cast<uint32_t>(static_cast<int32_t>(x))); mem_w32(pt + 4, static_cast<uint32_t>(static_cast<int32_t>(y))); }
        ret_stdcall(c, 1, 1);
    });
    u("SetCursor", [](X86Context* c) {
        uint32_t hcur = stack_arg(c, 0);
        uint32_t prev = g_current_hcursor.exchange(hcur, std::memory_order_relaxed);
        g_cursor_is_null.store(hcur == 0, std::memory_order_relaxed);
        sync_sdl_cursor_visibility();
        ret_stdcall(c, 1, prev);
    });
    u("ShowCursor", [](X86Context* c) {
        bool show = stack_arg(c, 0) != 0;
        int32_t next = show ? (g_cursor_show_count.fetch_add(1, std::memory_order_relaxed) + 1)
                            : (g_cursor_show_count.fetch_sub(1, std::memory_order_relaxed) - 1);
        sync_sdl_cursor_visibility();
        ret_stdcall(c, 1, static_cast<uint32_t>(next));
    });
    u("LoadCursorA", [](X86Context* c) { ret_stdcall(c, 2, 0x00010002u); });
    u("SetCapture", [](X86Context* c) { ret_stdcall(c, 1, stack_arg(c, 0)); });
    u("ReleaseCapture", [](X86Context* c) { ret_stdcall(c, 0, 1); });
    u("GetDC", [](X86Context* c) { ret_stdcall(c, 1, 0x00020001u); });
    u("ReleaseDC", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    u("BeginPaint", [](X86Context* c) { ret_stdcall(c, 2, 0x00020001u); });
    u("EndPaint", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    u("InvalidateRect", [](X86Context* c) { ret_stdcall(c, 3, 1); });
    u("InvalidateRgn", [](X86Context* c) { ret_stdcall(c, 3, 1); });
    u("RedrawWindow", [](X86Context* c) { ret_stdcall(c, 4, 1); });
    u("FillRect", [](X86Context* c) { ret_stdcall(c, 3, 1); });
    u("GetSysColor", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    u("SystemParametersInfoA", [](X86Context* c) { ret_stdcall(c, 4, 1); });
    u("RegisterDeviceNotificationA", [](X86Context* c) { ret_stdcall(c, 3, 0x00030001u); });
    u("UnhookWindowsHookEx", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    u("CreateAcceleratorTableA", [](X86Context* c) { ret_stdcall(c, 2, 0x00030002u); });
    u("DestroyAcceleratorTable", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    u("CharNextA", [](X86Context* c) {
        uint32_t p = stack_arg(c, 0);
        ret_stdcall(c, 1, (p && g_mem[p]) ? (p + 1) : p);
    });
    u("MessageBoxA", [](X86Context* c) {
        std::string txt = read_guest_cstr(stack_arg(c, 1));
        std::string cap = read_guest_cstr(stack_arg(c, 2));
        std::fprintf(stderr, "[MessageBoxA] %s: %s\n", cap.c_str(), txt.c_str());
        ret_stdcall(c, 4, 1); // IDOK
    });
    // wsprintfA is __cdecl!
    u("wsprintfA", [](X86Context* c) {
        uint32_t n = format_wsprintf_a(c, stack_arg(c, 0), stack_arg(c, 1), 2);
        ret_cdecl(c, n);
    });

    // ---- GDI32 ----
    g("GetDeviceCaps", [](X86Context* c) {
        uint32_t idx = stack_arg(c, 1);
        auto desktop = get_native_desktop_mode();
        if (idx == 8) ret_stdcall(c, 2, desktop.width);        // HORZRES
        else if (idx == 10) ret_stdcall(c, 2, desktop.height); // VERTRES
        else if (idx == 12) ret_stdcall(c, 2, 32);             // BITSPIXEL
        else if (idx == 88 || idx == 90) ret_stdcall(c, 2, 96); // LOGPIXELS
        else ret_stdcall(c, 2, 0);
    });
    g("CreateDCA", [](X86Context* c) { ret_stdcall(c, 4, 0x00020002u); });
    g("CreateCompatibleDC", [](X86Context* c) { ret_stdcall(c, 1, 0x00020003u); });
    g("DeleteDC", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    g("CreateSolidBrush", [](X86Context* c) { ret_stdcall(c, 1, 0x00020004u); });
    g("CreateCompatibleBitmap", [](X86Context* c) { ret_stdcall(c, 3, 0x00020005u); });
    g("GetStockObject", [](X86Context* c) { ret_stdcall(c, 1, 0x00020006u); });
    g("SelectObject", [](X86Context* c) { ret_stdcall(c, 2, 0x00020006u); });
    g("DeleteObject", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    g("GetObjectA", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    g("BitBlt", [](X86Context* c) { ret_stdcall(c, 9, 1); });
    g("ExtEscape", [](X86Context* c) { ret_stdcall(c, 6, 0); });
}

}  // namespace bp::win32
