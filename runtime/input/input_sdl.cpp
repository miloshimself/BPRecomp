#include "dispatch.h"
#include "memory.h"
#include "win32_common.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace bp::win32 {

namespace {

constexpr uint32_t DI_OK_VAL              = 0x00000000u;
constexpr uint32_t DIERR_INVALIDPARAM     = 0x80070057u;
constexpr uint32_t DIERR_OBJECTNOTFOUND   = 0x80070002u;
constexpr uint32_t DIERR_UNSUPPORTED      = 0x80004001u;

// Standard DirectInput GUIDs (first DWORD is sufficient to distinguish SysMouse/SysKeyboard)
constexpr uint32_t GUID_SYSMOUSE_D1       = 0x6F1D2B60u;
constexpr uint32_t GUID_SYSKEYBOARD_D1    = 0x6F1D2B61u;
constexpr uint32_t GUID_GAMEPAD_BASE_D1   = 0x6F1D2B70u;
constexpr uint32_t GUID_JOYSTICK_BASE_D1  = 0x6F1D2B80u;
constexpr uint32_t XINPUT_VIDPID_D1       = 0x028E045Eu; // Standard Xbox 360 VID=045E PID=028E (matches WMI IG_00)

enum class DiDevKind { Keyboard, Mouse, Gamepad, Joystick };

struct DiDeviceObj {
    uint32_t id = 0;
    uint32_t ref_count = 1;
    DiDevKind kind = DiDevKind::Keyboard;
    int slot_idx = 0;
    bool is_driving = false;
    bool acquired = false;
    int32_t axis_min = 0;
    int32_t axis_max = 65535;
    uint32_t vidpid = XINPUT_VIDPID_D1;
    std::string dev_name;
    float prev_mouse_x = 0.0f;
    float prev_mouse_y = 0.0f;
    float mouse_accum_x = 0.0f;
    float mouse_accum_y = 0.0f;
    bool mouse_init = false;
};

struct DiEffectObj {
    uint32_t id = 0;
    uint32_t ref_count = 1;
    uint32_t dev_id = 0;
    uint32_t magnitude = 0; // 0..10000
    bool active = false;
};

bool is_driving_device_name(const char* nm) {
    if (!nm) return false;
    std::string s(nm);
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s.find("wheel") != std::string::npos || s.find("driving") != std::string::npos ||
           s.find("g25") != std::string::npos || s.find("g27") != std::string::npos ||
           s.find("g29") != std::string::npos || s.find("g920") != std::string::npos ||
           s.find("g923") != std::string::npos || s.find("momo") != std::string::npos ||
           s.find("thrustmaster") != std::string::npos || s.find("fanatec") != std::string::npos;
}

struct InputState {
    std::mutex mtx;
    uint32_t vt_di8 = 0;
    uint32_t vt_dev = 0;
    uint32_t vt_effect = 0;
    uint32_t di8_va = 0;
    uint32_t di8_ref_count = 1;
    uint32_t next_id = 1;
    std::unordered_map<uint32_t, std::shared_ptr<DiDeviceObj>> devices;
    std::unordered_map<uint32_t, std::shared_ptr<DiEffectObj>> effects;

    SDL_Gamepad* gamepads[4] = {};
    SDL_JoystickID gamepad_ids[4] = {};
    SDL_Joystick* raw_joysticks[4] = {};
    SDL_JoystickID raw_joy_ids[4] = {};
    uint32_t xinput_packet[4] = {};
    uint8_t prev_xinput_pad[4][12] = {};
    bool prev_xinput_valid[4] = {};
    bool focus_rumble_cleared = false;
    uint64_t last_refresh_ms = 0;

    void refresh_gamepads(bool force = false) {
        uint64_t now_ms = SDL_GetTicks();
        if (!force && last_refresh_ms != 0 && (now_ms - last_refresh_ms) < 500u) return;
        last_refresh_ms = now_ms;
        int count = 0;
        SDL_JoystickID* ids = SDL_GetJoysticks(&count);
        if (!ids) return;
        std::vector<SDL_JoystickID> gp_ids;
        std::vector<SDL_JoystickID> raw_ids;
        for (int i = 0; i < count; ++i) {
            if (SDL_IsGamepad(ids[i])) gp_ids.push_back(ids[i]);
            else raw_ids.push_back(ids[i]);
        }
        SDL_free(ids);

        // Preserve stable slot indices for already-open gamepads; close disconnected ones first.
        for (int i = 0; i < 4; ++i) {
            if (gamepads[i]) {
                bool still_present = std::find(gp_ids.begin(), gp_ids.end(), gamepad_ids[i]) != gp_ids.end();
                if (!still_present) {
                    SDL_CloseGamepad(gamepads[i]);
                    gamepads[i] = nullptr;
                    gamepad_ids[i] = 0;
                    prev_xinput_valid[i] = false;
                }
            }
            if (raw_joysticks[i]) {
                bool still_present = std::find(raw_ids.begin(), raw_ids.end(), raw_joy_ids[i]) != raw_ids.end();
                if (!still_present) {
                    SDL_CloseJoystick(raw_joysticks[i]);
                    raw_joysticks[i] = nullptr;
                    raw_joy_ids[i] = 0;
                }
            }
        }
        // Assign newly connected gamepads/joysticks into the first free slot.
        for (SDL_JoystickID jid : gp_ids) {
            bool already = false;
            for (int i = 0; i < 4; ++i) if (gamepads[i] && gamepad_ids[i] == jid) { already = true; break; }
            if (already) continue;
            for (int i = 0; i < 4; ++i) {
                if (!gamepads[i]) {
                    gamepads[i] = SDL_OpenGamepad(jid);
                    gamepad_ids[i] = gamepads[i] ? jid : 0;
                    prev_xinput_valid[i] = false;
                    break;
                }
            }
        }
        for (SDL_JoystickID jid : raw_ids) {
            bool already = false;
            for (int i = 0; i < 4; ++i) if (raw_joysticks[i] && raw_joy_ids[i] == jid) { already = true; break; }
            if (already) continue;
            for (int i = 0; i < 4; ++i) {
                if (!raw_joysticks[i]) {
                    raw_joysticks[i] = SDL_OpenJoystick(jid);
                    raw_joy_ids[i] = raw_joysticks[i] ? jid : 0;
                    break;
                }
            }
        }
    }

    void stop_all_rumble() {
        for (int i = 0; i < 4; ++i) {
            if (gamepads[i]) SDL_RumbleGamepad(gamepads[i], 0, 0, 0);
            if (raw_joysticks[i]) SDL_RumbleJoystick(raw_joysticks[i], 0, 0, 0);
        }
    }

    void rumble_device(const std::shared_ptr<DiDeviceObj>& dev, uint16_t lo, uint16_t hi, uint32_t ms) {
        if (!dev) return;
        if (!is_app_focused()) { lo = 0; hi = 0; ms = 0; }
        if (dev->kind == DiDevKind::Gamepad && dev->slot_idx < 4 && gamepads[dev->slot_idx]) {
            SDL_RumbleGamepad(gamepads[dev->slot_idx], lo, hi, ms);
        } else if (dev->kind == DiDevKind::Joystick && dev->slot_idx < 4 && raw_joysticks[dev->slot_idx]) {
            SDL_RumbleJoystick(raw_joysticks[dev->slot_idx], lo, hi, ms);
        }
    }
};

InputState& g_inp() {
    static InputState inst;
    return inst;
}

uint32_t alloc_com(uint32_t vt, uint32_t id) {
    uint32_t va = GuestMemory::instance().alloc_com_mem(16u, 16u);
    mem_w32(va + 0, vt);
    mem_w32(va + 4, id);
    return va;
}

// Complete SDL_Scancode -> DirectInput DIK_* scancode lookup
uint8_t sdl_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE:       return 0x01;
        case SDL_SCANCODE_1:            return 0x02;
        case SDL_SCANCODE_2:            return 0x03;
        case SDL_SCANCODE_3:            return 0x04;
        case SDL_SCANCODE_4:            return 0x05;
        case SDL_SCANCODE_5:            return 0x06;
        case SDL_SCANCODE_6:            return 0x07;
        case SDL_SCANCODE_7:            return 0x08;
        case SDL_SCANCODE_8:            return 0x09;
        case SDL_SCANCODE_9:            return 0x0A;
        case SDL_SCANCODE_0:            return 0x0B;
        case SDL_SCANCODE_MINUS:        return 0x0C;
        case SDL_SCANCODE_EQUALS:       return 0x0D;
        case SDL_SCANCODE_BACKSPACE:    return 0x0E;
        case SDL_SCANCODE_TAB:          return 0x0F;
        case SDL_SCANCODE_Q:            return 0x10;
        case SDL_SCANCODE_W:            return 0x11;
        case SDL_SCANCODE_E:            return 0x12;
        case SDL_SCANCODE_R:            return 0x13;
        case SDL_SCANCODE_T:            return 0x14;
        case SDL_SCANCODE_Y:            return 0x15;
        case SDL_SCANCODE_U:            return 0x16;
        case SDL_SCANCODE_I:            return 0x17;
        case SDL_SCANCODE_O:            return 0x18;
        case SDL_SCANCODE_P:            return 0x19;
        case SDL_SCANCODE_LEFTBRACKET:  return 0x1A;
        case SDL_SCANCODE_RIGHTBRACKET: return 0x1B;
        case SDL_SCANCODE_RETURN:       return 0x1C;
        case SDL_SCANCODE_LCTRL:        return 0x1D;
        case SDL_SCANCODE_A:            return 0x1E;
        case SDL_SCANCODE_S:            return 0x1F;
        case SDL_SCANCODE_D:            return 0x20;
        case SDL_SCANCODE_F:            return 0x21;
        case SDL_SCANCODE_G:            return 0x22;
        case SDL_SCANCODE_H:            return 0x23;
        case SDL_SCANCODE_J:            return 0x24;
        case SDL_SCANCODE_K:            return 0x25;
        case SDL_SCANCODE_L:            return 0x26;
        case SDL_SCANCODE_SEMICOLON:    return 0x27;
        case SDL_SCANCODE_APOSTROPHE:   return 0x28;
        case SDL_SCANCODE_GRAVE:        return 0x29;
        case SDL_SCANCODE_LSHIFT:       return 0x2A;
        case SDL_SCANCODE_BACKSLASH:    return 0x2B;
        case SDL_SCANCODE_Z:            return 0x2C;
        case SDL_SCANCODE_X:            return 0x2D;
        case SDL_SCANCODE_C:            return 0x2E;
        case SDL_SCANCODE_V:            return 0x2F;
        case SDL_SCANCODE_B:            return 0x30;
        case SDL_SCANCODE_N:            return 0x31;
        case SDL_SCANCODE_M:            return 0x32;
        case SDL_SCANCODE_COMMA:        return 0x33;
        case SDL_SCANCODE_PERIOD:       return 0x34;
        case SDL_SCANCODE_SLASH:        return 0x35;
        case SDL_SCANCODE_RSHIFT:       return 0x36;
        case SDL_SCANCODE_KP_MULTIPLY:  return 0x37;
        case SDL_SCANCODE_LALT:         return 0x38;
        case SDL_SCANCODE_SPACE:        return 0x39;
        case SDL_SCANCODE_CAPSLOCK:     return 0x3A;
        case SDL_SCANCODE_F1:           return 0x3B;
        case SDL_SCANCODE_F2:           return 0x3C;
        case SDL_SCANCODE_F3:           return 0x3D;
        case SDL_SCANCODE_F4:           return 0x3E;
        case SDL_SCANCODE_F5:           return 0x3F;
        case SDL_SCANCODE_F6:           return 0x40;
        case SDL_SCANCODE_F7:           return 0x41;
        case SDL_SCANCODE_F8:           return 0x42;
        case SDL_SCANCODE_F9:           return 0x43;
        case SDL_SCANCODE_F10:          return 0x44;
        case SDL_SCANCODE_NUMLOCKCLEAR: return 0x45;
        case SDL_SCANCODE_SCROLLLOCK:   return 0x46;
        case SDL_SCANCODE_KP_7:         return 0x47;
        case SDL_SCANCODE_KP_8:         return 0x48;
        case SDL_SCANCODE_KP_9:         return 0x49;
        case SDL_SCANCODE_KP_MINUS:     return 0x4A;
        case SDL_SCANCODE_KP_4:         return 0x4B;
        case SDL_SCANCODE_KP_5:         return 0x4C;
        case SDL_SCANCODE_KP_6:         return 0x4D;
        case SDL_SCANCODE_KP_PLUS:      return 0x4E;
        case SDL_SCANCODE_KP_1:         return 0x4F;
        case SDL_SCANCODE_KP_2:         return 0x50;
        case SDL_SCANCODE_KP_3:         return 0x51;
        case SDL_SCANCODE_KP_0:         return 0x52;
        case SDL_SCANCODE_KP_PERIOD:    return 0x53;
        case SDL_SCANCODE_NONUSBACKSLASH: return 0x56;
        case SDL_SCANCODE_F11:          return 0x57;
        case SDL_SCANCODE_F12:          return 0x58;
        case SDL_SCANCODE_F13:          return 0x64;
        case SDL_SCANCODE_F14:          return 0x65;
        case SDL_SCANCODE_F15:          return 0x66;
        case SDL_SCANCODE_KP_EQUALS:    return 0x8D;
        case SDL_SCANCODE_KP_ENTER:     return 0x9C;
        case SDL_SCANCODE_RCTRL:        return 0x9D;
        case SDL_SCANCODE_KP_DIVIDE:    return 0xB5;
        case SDL_SCANCODE_PRINTSCREEN:  return 0xB7;
        case SDL_SCANCODE_RALT:         return 0xB8;
        case SDL_SCANCODE_PAUSE:        return 0xC5;
        case SDL_SCANCODE_HOME:         return 0xC7;
        case SDL_SCANCODE_UP:           return 0xC8;
        case SDL_SCANCODE_PAGEUP:       return 0xC9;
        case SDL_SCANCODE_LEFT:         return 0xCB;
        case SDL_SCANCODE_RIGHT:        return 0xCD;
        case SDL_SCANCODE_END:          return 0xCF;
        case SDL_SCANCODE_DOWN:         return 0xD0;
        case SDL_SCANCODE_PAGEDOWN:     return 0xD1;
        case SDL_SCANCODE_INSERT:       return 0xD2;
        case SDL_SCANCODE_DELETE:       return 0xD3;
        case SDL_SCANCODE_LGUI:         return 0xDB;
        case SDL_SCANCODE_RGUI:         return 0xDC;
        case SDL_SCANCODE_APPLICATION:  return 0xDD;
        default:                        return 0;
    }
}

void write_guid_full(uint32_t va, uint32_t d1, uint16_t d2) {
    mem_w32(va + 0, d1);
    mem_w16(va + 4, d2);
    mem_w16(va + 6, 0x11CF);
    const uint8_t d4[8] = {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00};
    std::memcpy(g_mem + va + 8, d4, 8);
}

void write_guid(uint32_t va, uint32_t d1) {
    write_guid_full(va, d1, 0xD5A0);
}

// Standard Windows DirectInput US-English key names by DIK scancode (0x01..0xDF)
const char* dik_key_name(uint32_t dik) {
    switch (dik) {
        case 0x01: return "Esc";
        case 0x02: return "1";
        case 0x03: return "2";
        case 0x04: return "3";
        case 0x05: return "4";
        case 0x06: return "5";
        case 0x07: return "6";
        case 0x08: return "7";
        case 0x09: return "8";
        case 0x0A: return "9";
        case 0x0B: return "0";
        case 0x0C: return "-";
        case 0x0D: return "=";
        case 0x0E: return "Backspace";
        case 0x0F: return "Tab";
        case 0x10: return "Q";
        case 0x11: return "W";
        case 0x12: return "E";
        case 0x13: return "R";
        case 0x14: return "T";
        case 0x15: return "Y";
        case 0x16: return "U";
        case 0x17: return "I";
        case 0x18: return "O";
        case 0x19: return "P";
        case 0x1A: return "[";
        case 0x1B: return "]";
        case 0x1C: return "Enter";
        case 0x1D: return "Ctrl";
        case 0x1E: return "A";
        case 0x1F: return "S";
        case 0x20: return "D";
        case 0x21: return "F";
        case 0x22: return "G";
        case 0x23: return "H";
        case 0x24: return "J";
        case 0x25: return "K";
        case 0x26: return "L";
        case 0x27: return ";";
        case 0x28: return "'";
        case 0x29: return "`";
        case 0x2A: return "Shift";
        case 0x2B: return "\\";
        case 0x2C: return "Z";
        case 0x2D: return "X";
        case 0x2E: return "C";
        case 0x2F: return "V";
        case 0x30: return "B";
        case 0x31: return "N";
        case 0x32: return "M";
        case 0x33: return ",";
        case 0x34: return ".";
        case 0x35: return "/";
        case 0x36: return "Right Shift";
        case 0x37: return "Num *";
        case 0x38: return "Alt";
        case 0x39: return "Space";
        case 0x3A: return "Caps Lock";
        case 0x3B: return "F1";
        case 0x3C: return "F2";
        case 0x3D: return "F3";
        case 0x3E: return "F4";
        case 0x3F: return "F5";
        case 0x40: return "F6";
        case 0x41: return "F7";
        case 0x42: return "F8";
        case 0x43: return "F9";
        case 0x44: return "F10";
        case 0x45: return "Num Lock";
        case 0x46: return "Scroll Lock";
        case 0x47: return "Num 7";
        case 0x48: return "Num 8";
        case 0x49: return "Num 9";
        case 0x4A: return "Num -";
        case 0x4B: return "Num 4";
        case 0x4C: return "Num 5";
        case 0x4D: return "Num 6";
        case 0x4E: return "Num +";
        case 0x4F: return "Num 1";
        case 0x50: return "Num 2";
        case 0x51: return "Num 3";
        case 0x52: return "Num 0";
        case 0x53: return "Num Del";
        case 0x56: return "OEM 102";
        case 0x57: return "F11";
        case 0x58: return "F12";
        case 0x64: return "F13";
        case 0x65: return "F14";
        case 0x66: return "F15";
        case 0x8D: return "Num =";
        case 0x9C: return "Num Enter";
        case 0x9D: return "Right Ctrl";
        case 0xB5: return "Num /";
        case 0xB7: return "Sys Req";
        case 0xB8: return "Right Alt";
        case 0xC5: return "Pause";
        case 0xC7: return "Home";
        case 0xC8: return "Up";
        case 0xC9: return "Page Up";
        case 0xCB: return "Left";
        case 0xCD: return "Right";
        case 0xCF: return "End";
        case 0xD0: return "Down";
        case 0xD1: return "Page Down";
        case 0xD2: return "Insert";
        case 0xD3: return "Delete";
        case 0xDB: return "Left Windows";
        case 0xDC: return "Right Windows";
        case 0xDD: return "Apps";
        default: return nullptr;
    }
}

struct DiObjDesc {
    uint32_t guid_d1;
    uint16_t guid_d2;
    uint32_t dw_ofs;
    uint32_t dw_type;
    std::string name;
};

std::vector<DiObjDesc> get_device_objects(DiDevKind kind) {
    std::vector<DiObjDesc> out;
    if (kind == DiDevKind::Keyboard) {
        for (uint32_t dik = 1; dik <= 0xDF; ++dik) {
            const char* nm = dik_key_name(dik);
            if (!nm) continue;
            // GUID_Key = {55728220-D33C-11CF-BFC7-444553540000}, DIDFT_PSHBUTTON = 0x04
            out.push_back({0x55728220u, 0xD33Cu, dik, (dik << 8) | 0x00000004u, nm});
        }
    } else if (kind == DiDevKind::Mouse) {
        out.push_back({0xA36D02E0u, 0xC9F3u, 0,  (0u << 8) | 0x00000001u, "X-Axis"});
        out.push_back({0xA36D02E1u, 0xC9F3u, 4,  (1u << 8) | 0x00000001u, "Y-Axis"});
        out.push_back({0xA36D02E2u, 0xC9F3u, 8,  (2u << 8) | 0x00000001u, "Wheel"});
        for (uint32_t b = 0; b < 8; ++b) {
            out.push_back({0xA36D02F0u, 0xC9F3u, 12 + b, (b << 8) | 0x00000004u, "Button " + std::to_string(b)});
        }
    } else {
        static const struct { uint32_t d1; uint32_t ofs; const char* nm; } kAxes[6] = {
            {0xA36D02E0u, 0,  "X Axis"},
            {0xA36D02E1u, 4,  "Y Axis"},
            {0xA36D02E2u, 8,  "Z Axis"},
            {0xA36D02F4u, 12, "X Rotation"},
            {0xA36D02F5u, 16, "Y Rotation"},
            {0xA36D02E3u, 20, "Z Rotation"},
        };
        for (uint32_t a = 0; a < 6; ++a) {
            out.push_back({kAxes[a].d1, 0xC9F3u, kAxes[a].ofs, (a << 8) | 0x00000002u, kAxes[a].nm});
        }
        out.push_back({0xA36D02E4u, 0xC9F3u, 24, (6u << 8) | 0x00000002u, "Slider 0"});
        out.push_back({0xA36D02E4u, 0xC9F3u, 28, (7u << 8) | 0x00000002u, "Slider 1"});
        out.push_back({0xA36D02F2u, 0xC9F3u, 32, (0u << 8) | 0x00000010u, "Hat Switch"});
        for (uint32_t b = 0; b < 32; ++b) {
            out.push_back({0xA36D02F0u, 0xC9F3u, 48 + b, (b << 8) | 0x00000004u, "Button " + std::to_string(b)});
        }
    }
    return out;
}

void write_device_object_instance_w(uint32_t va, uint32_t max_sz, const DiObjDesc& obj, bool ff_axis = false) {
    if (max_sz < 0x228u) return;
    uint32_t sz = (max_sz >= 0x240u) ? 0x240u : max_sz;
    std::memset(g_mem + va, 0, sz);
    mem_w32(va + 0x00, sz);
    write_guid_full(va + 0x04, obj.guid_d1, obj.guid_d2);
    mem_w32(va + 0x14, obj.dw_ofs);
    mem_w32(va + 0x18, obj.dw_type);
    mem_w32(va + 0x1C, ff_axis ? 0x00000001u : 0u); // DIDOI_FFACTUATOR on X/Y axes for FFB
    write_guest_wstr(va + 0x20, 260, obj.name);
}

uint32_t parse_dieffect_magnitude(uint32_t peff, uint32_t fallback_mag) {
    if (!peff) return fallback_mag;
    uint32_t gain = mem_r32(peff + 0x10); // dwGain (0..10000)
    if (gain > 10000u) gain = 10000u;
    uint32_t cb_tp = mem_r32(peff + 0x2C);
    uint32_t p_tp = mem_r32(peff + 0x30);
    uint32_t base_mag = 10000u;
    if (p_tp && cb_tp == 4u) { // DICONSTANTFORCE { LONG lMagnitude; }
        int32_t lm = static_cast<int32_t>(mem_r32(p_tp));
        base_mag = static_cast<uint32_t>(std::min<int64_t>(10000, std::llabs(static_cast<int64_t>(lm))));
    } else if (p_tp && cb_tp == 8u) { // DIRAMPFORCE { LONG lStart; LONG lEnd; }
        int32_t ls = static_cast<int32_t>(mem_r32(p_tp));
        int32_t le = static_cast<int32_t>(mem_r32(p_tp + 4));
        int64_t m = std::max(std::llabs(static_cast<int64_t>(ls)), std::llabs(static_cast<int64_t>(le)));
        base_mag = static_cast<uint32_t>(std::min<int64_t>(10000, m));
    } else if (p_tp && cb_tp == 16u) { // DIPERIODIC { DWORD dwMagnitude; ... }
        base_mag = std::min<uint32_t>(10000u, mem_r32(p_tp));
    } else {
        return gain;
    }
    return (base_mag * gain) / 10000u;
}

void write_device_instance_w(uint32_t va, uint32_t guid_inst_d1, uint32_t guid_prod_d1, uint32_t dev_type, const std::string& name) {
    // DIDEVICEINSTANCEW: dwSize=1100 (0x44C)
    std::memset(g_mem + va, 0, 1100);
    mem_w32(va + 0, 1100);
    write_guid(va + 4, guid_inst_d1);
    write_guid(va + 20, guid_prod_d1);
    mem_w32(va + 36, dev_type);
    write_guest_wstr(va + 40, 260, name);
    write_guest_wstr(va + 560, 260, name);
}

uint32_t di_stub(const std::string& name, uint32_t nargs, uint32_t ret = DI_OK_VAL) {
    return Dispatch::instance().register_com_thunk(name, [nargs, ret](X86Context* c) {
        ret_stdcall(c, nargs, ret);
    });
}

void build_dinput_vtables() {
    static std::once_flag once;
    std::call_once(once, []() {
    auto& st = g_inp();
    auto& d = Dispatch::instance();

    auto th = [&](const char* name, ThunkHandler fn) {
        return d.register_com_thunk(name, fn);
    };

    // ---- IDirectInputEffect (13 slots) ----
    {
        std::vector<uint32_t> vt(13);
        vt[0] = th("DIEffect::QI", [](X86Context* c) {
            uint32_t self = stack_arg(c, 0);
            uint32_t ppv = stack_arg(c, 2);
            if (!ppv) { ret_stdcall(c, 3, DIERR_INVALIDPARAM); return; }
            uint32_t eid = mem_r32(self + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (auto it = g.effects.find(eid); it != g.effects.end()) it->second->ref_count++;
            mem_w32(ppv, self);
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        vt[1] = th("DIEffect::AddRef", [](X86Context* c) {
            uint32_t eid = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t rc = 1;
            if (auto it = g.effects.find(eid); it != g.effects.end()) rc = ++it->second->ref_count;
            ret_stdcall(c, 1, rc);
        });
        vt[2] = th("DIEffect::Release", [](X86Context* c) {
            uint32_t eid = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t rc = 0;
            auto it = g.effects.find(eid);
            if (it != g.effects.end()) {
                if (it->second->ref_count > 1) {
                    rc = --it->second->ref_count;
                } else {
                    auto dit = g.devices.find(it->second->dev_id);
                    if (dit != g.devices.end()) g.rumble_device(dit->second, 0, 0, 0);
                    g.effects.erase(it);
                }
            }
            ret_stdcall(c, 1, rc);
        });
        vt[3] = di_stub("DIEffect::Initialize", 4);
        vt[4] = di_stub("DIEffect::GetEffectGuid", 2);
        vt[5] = di_stub("DIEffect::GetParameters", 3);
        vt[6] = th("DIEffect::SetParameters", [](X86Context* c) {
            uint32_t eid = mem_r32(stack_arg(c, 0) + 4);
            uint32_t peff = stack_arg(c, 1);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.effects.find(eid);
            if (it != g.effects.end() && peff) {
                uint32_t mag = parse_dieffect_magnitude(peff, it->second->magnitude);
                it->second->magnitude = mag;
                if (it->second->active) {
                    uint16_t level = static_cast<uint16_t>(std::min<uint32_t>(65535u, (mag * 65535u) / 10000u));
                    auto dit = g.devices.find(it->second->dev_id);
                    if (dit != g.devices.end()) g.rumble_device(dit->second, level, level, level > 0 ? 5000 : 0);
                }
            }
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        vt[7] = th("DIEffect::Start", [](X86Context* c) {
            uint32_t eid = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.effects.find(eid);
            if (it != g.effects.end()) {
                it->second->active = true;
                uint16_t level = static_cast<uint16_t>(std::min<uint32_t>(65535u, (it->second->magnitude * 65535u) / 10000u));
                auto dit = g.devices.find(it->second->dev_id);
                if (dit != g.devices.end() && level > 0) g.rumble_device(dit->second, level, level, 5000);
            }
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        auto stop_eff = [](X86Context* c) {
            uint32_t eid = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.effects.find(eid);
            if (it != g.effects.end()) {
                it->second->active = false;
                auto dit = g.devices.find(it->second->dev_id);
                if (dit != g.devices.end()) g.rumble_device(dit->second, 0, 0, 0);
            }
            ret_stdcall(c, 1, DI_OK_VAL);
        };
        vt[8] = th("DIEffect::Stop", stop_eff);
        vt[9] = di_stub("DIEffect::GetEffectStatus", 2);
        vt[10] = di_stub("DIEffect::Download", 1);
        vt[11] = th("DIEffect::Unload", stop_eff);
        vt[12] = di_stub("DIEffect::Escape", 2);
        st.vt_effect = d.create_com_vtable(vt);
    }

    // ---- IDirectInputDevice8W (32 slots: 0..31) ----
    {
        std::vector<uint32_t> vt(32);
        vt[0] = th("DIDev::QI", [](X86Context* c) {
            uint32_t self = stack_arg(c, 0);
            uint32_t ppv = stack_arg(c, 2);
            if (!ppv) { ret_stdcall(c, 3, DIERR_INVALIDPARAM); return; }
            uint32_t id = mem_r32(self + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (auto it = g.devices.find(id); it != g.devices.end()) it->second->ref_count++;
            mem_w32(ppv, self);
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        vt[1] = th("DIDev::AddRef", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t rc = 1;
            if (auto it = g.devices.find(id); it != g.devices.end()) rc = ++it->second->ref_count;
            ret_stdcall(c, 1, rc);
        });
        vt[2] = th("DIDev::Release", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t rc = 0;
            auto it = g.devices.find(id);
            if (it != g.devices.end()) {
                if (it->second->ref_count > 1) {
                    rc = --it->second->ref_count;
                } else {
                    g.rumble_device(it->second, 0, 0, 0);
                    g.devices.erase(it);
                }
            }
            ret_stdcall(c, 1, rc);
        });
        vt[3] = th("DIDev::GetCapabilities", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t pcaps = stack_arg(c, 1);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pcaps && g.devices.count(id)) {
                auto& dev = g.devices[id];
                uint32_t sz = mem_r32(pcaps);
                if (sz >= 44) {
                    std::memset(g_mem + pcaps + 4, 0, sz - 4);
                    mem_w32(pcaps + 4, 1u); // DIDC_ATTACHED
                    if (dev->kind == DiDevKind::Keyboard) {
                        mem_w32(pcaps + 8, 0x00000413u); // DI8DEVTYPE_KEYBOARD
                        mem_w32(pcaps + 16, 128);        // dwButtons
                    } else if (dev->kind == DiDevKind::Mouse) {
                        mem_w32(pcaps + 8, 0x00000212u); // DI8DEVTYPE_MOUSE
                        mem_w32(pcaps + 12, 3);          // dwAxes
                        mem_w32(pcaps + 16, 8);          // dwButtons
                    } else {
                        mem_w32(pcaps + 4, 0x00000101u); // DIDC_ATTACHED | DIDC_FORCEFEEDBACK
                        uint32_t dt = (dev->kind == DiDevKind::Joystick)
                                      ? (dev->is_driving ? 0x00000216u : 0x00000214u)
                                      : 0x00000215u;
                        mem_w32(pcaps + 8, dt);
                        mem_w32(pcaps + 12, 8);          // dwAxes (6 + 2 sliders)
                        mem_w32(pcaps + 16, 32);         // dwButtons
                        mem_w32(pcaps + 20, 1);          // dwPOVs
                        mem_w32(pcaps + 24, 10000);      // dwFFSamplePeriod (10ms)
                        mem_w32(pcaps + 28, 10000);      // dwFFMinTimeResolution
                        mem_w32(pcaps + 32, 1);          // dwFirmwareRevision
                        mem_w32(pcaps + 36, 1);          // dwHardwareRevision
                        mem_w32(pcaps + 40, 1);          // dwFFDriverVersion
                    }
                }
            }
            ret_stdcall(c, 2, DI_OK_VAL);
        });
        vt[4] = th("DIDev::EnumObjects", [](X86Context* c) {
            // (this, lpCallback, pvRef, dwFlags)
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t cb_va = stack_arg(c, 1);
            uint32_t pv_ref = stack_arg(c, 2);
            uint32_t dw_flags = stack_arg(c, 3);
            DiDevKind kind = DiDevKind::Keyboard;
            {
                auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.devices.find(id);
                if (it == g.devices.end()) { ret_stdcall(c, 4, DI_OK_VAL); return; }
                kind = it->second->kind;
            }
            if (cb_va) {
                auto objs = get_device_objects(kind);
                uint32_t obj_va = GuestMemory::instance().heap_alloc(0x240u, true);
                for (const auto& obj : objs) {
                    uint32_t tmask = dw_flags & 0xFFu;
                    if (tmask != 0 && ((obj.dw_type & tmask) == 0)) continue;
                    bool ff_ax = (kind == DiDevKind::Gamepad || kind == DiDevKind::Joystick) && (obj.dw_ofs == 0 || obj.dw_ofs == 4);
                    write_device_object_instance_w(obj_va, 0x240u, obj, ff_ax);
                    X86Context sub = *c;
                    push32(&sub, pv_ref);
                    push32(&sub, obj_va);
                    push32(&sub, 0x00000000u);
                    Dispatch::instance().call_va(&sub, cb_va);
                    if (sub.eax == 0) break; // DIENUM_STOP
                }
                GuestMemory::instance().heap_free(obj_va);
            }
            ret_stdcall(c, 4, DI_OK_VAL);
        });
        vt[5] = th("DIDev::GetProperty", [](X86Context* c) {
            // (this, rguidProp, pdiph)
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t prop = stack_arg(c, 1);
            uint32_t pdiph = stack_arg(c, 2);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pdiph && g.devices.count(id)) {
                auto& dev = g.devices[id];
                if (prop == 4u || prop == 18u || prop == 19u) { // DIPROP_RANGE / LOGICALRANGE / PHYSICALRANGE
                    if (dev->kind == DiDevKind::Keyboard) {
                        ret_stdcall(c, 3, DIERR_UNSUPPORTED);
                        return;
                    }
                    mem_w32(pdiph + 16, static_cast<uint32_t>(dev->axis_min));
                    mem_w32(pdiph + 20, static_cast<uint32_t>(dev->axis_max));
                } else if (prop == 1u) { // DIPROP_BUFFERSIZE
                    mem_w32(pdiph + 16, 32);
                } else if (prop == 5u) { // DIPROP_DEADZONE
                    mem_w32(pdiph + 16, 0u);
                } else if (prop == 6u) { // DIPROP_SATURATION
                    mem_w32(pdiph + 16, 10000u);
                } else if (prop == 15u) { // DIPROP_VIDPID
                    mem_w32(pdiph + 16, dev->vidpid);
                } else {
                    ret_stdcall(c, 3, DIERR_UNSUPPORTED);
                    return;
                }
            }
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        vt[6] = th("DIDev::SetProperty", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t prop = stack_arg(c, 1);
            uint32_t pdiph = stack_arg(c, 2);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pdiph && prop == 4u && g.devices.count(id)) {
                g.devices[id]->axis_min = static_cast<int32_t>(mem_r32(pdiph + 16));
                g.devices[id]->axis_max = static_cast<int32_t>(mem_r32(pdiph + 20));
            }
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        vt[7] = th("DIDev::Acquire", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.devices.count(id)) g.devices[id]->acquired = true;
            ret_stdcall(c, 1, DI_OK_VAL);
        });
        vt[8] = th("DIDev::Unacquire", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (g.devices.count(id)) g.devices[id]->acquired = false;
            ret_stdcall(c, 1, DI_OK_VAL);
        });
        vt[9] = th("DIDev::GetDeviceState", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t cb = stack_arg(c, 1);
            uint32_t pdata = stack_arg(c, 2);
            if (!pdata || cb == 0) { ret_stdcall(c, 3, DIERR_INVALIDPARAM); return; }
            std::memset(g_mem + pdata, 0, cb);

            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            auto it = g.devices.find(id);
            if (it == g.devices.end()) { ret_stdcall(c, 3, DI_OK_VAL); return; }
            auto& dev = it->second;

            if (!is_app_focused()) {
                if (!g.focus_rumble_cleared) {
                    g.stop_all_rumble();
                    g.focus_rumble_cleared = true;
                }
                if (dev->kind == DiDevKind::Mouse) {
                    dev->mouse_init = false;
                    dev->mouse_accum_x = 0.0f;
                    dev->mouse_accum_y = 0.0f;
                    (void)consume_mouse_wheel_delta();
                } else if ((dev->kind == DiDevKind::Gamepad || dev->kind == DiDevKind::Joystick) && cb >= 80) {
                    int32_t center = (dev->axis_min + dev->axis_max) / 2;
                    for (int a = 0; a < 6; ++a) mem_w32(pdata + a * 4, static_cast<uint32_t>(center));
                    mem_w32(pdata + 24, static_cast<uint32_t>(dev->axis_min));
                    mem_w32(pdata + 28, static_cast<uint32_t>(dev->axis_min));
                    for (int p = 0; p < 4; ++p) mem_w32(pdata + 32 + p * 4, 0xFFFFFFFFu);
                }
                ret_stdcall(c, 3, DI_OK_VAL);
                return;
            }
            g.focus_rumble_cleared = false;
            if (dev->kind == DiDevKind::Keyboard && cb >= 256) {
                int num_keys = 0;
                const bool* ks = SDL_GetKeyboardState(&num_keys);
                if (ks) {
                    for (int sc = 0; sc < num_keys && sc < SDL_SCANCODE_COUNT; ++sc) {
                        if (!ks[sc]) continue;
                        uint8_t dik = sdl_to_dik(static_cast<SDL_Scancode>(sc));
                        if (dik) g_mem[pdata + dik] = 0x80u;
                    }
                }
            } else if (dev->kind == DiDevKind::Mouse && cb >= 16) {
                float mx = 0, my = 0;
                SDL_MouseButtonFlags btns = SDL_GetMouseState(&mx, &my);
                int32_t dx = 0, dy = 0;
                if (dev->mouse_init) {
                    dev->mouse_accum_x += (mx - dev->prev_mouse_x);
                    dev->mouse_accum_y += (my - dev->prev_mouse_y);
                    dx = static_cast<int32_t>(std::trunc(dev->mouse_accum_x));
                    dy = static_cast<int32_t>(std::trunc(dev->mouse_accum_y));
                    dev->mouse_accum_x -= static_cast<float>(dx);
                    dev->mouse_accum_y -= static_cast<float>(dy);
                } else {
                    dev->mouse_accum_x = 0.0f;
                    dev->mouse_accum_y = 0.0f;
                }
                dev->prev_mouse_x = mx; dev->prev_mouse_y = my; dev->mouse_init = true;
                mem_w32(pdata + 0, static_cast<uint32_t>(dx));
                mem_w32(pdata + 4, static_cast<uint32_t>(dy));
                mem_w32(pdata + 8, static_cast<uint32_t>(consume_mouse_wheel_delta()));
                if (btns & SDL_BUTTON_LMASK)  g_mem[pdata + 12] = 0x80u;
                if (btns & SDL_BUTTON_RMASK)  g_mem[pdata + 13] = 0x80u;
                if (btns & SDL_BUTTON_MMASK)  g_mem[pdata + 14] = 0x80u;
                if (cb >= 20) {
                    if (btns & SDL_BUTTON_X1MASK) g_mem[pdata + 15] = 0x80u;
                    if (btns & SDL_BUTTON_X2MASK) g_mem[pdata + 16] = 0x80u;
                }
            } else if (dev->kind == DiDevKind::Gamepad && cb >= 80) {
                g.refresh_gamepads();
                SDL_Gamepad* pad = (dev->slot_idx < 4) ? g.gamepads[dev->slot_idx] : nullptr;
                int32_t center = (dev->axis_min + dev->axis_max) / 2;
                int32_t half = (dev->axis_max - dev->axis_min) / 2;
                int32_t span = dev->axis_max - dev->axis_min;
                auto scale_axis = [&](int16_t raw) -> uint32_t {
                    int32_t scaled = center + static_cast<int32_t>(std::lround((static_cast<double>(raw) / 32767.0) * half));
                    return static_cast<uint32_t>(std::clamp(scaled, dev->axis_min, dev->axis_max));
                };
                auto scale_trigger = [&](int16_t raw) -> uint32_t {
                    double t = std::clamp(static_cast<double>(raw) / 32767.0, 0.0, 1.0);
                    int32_t scaled = dev->axis_min + static_cast<int32_t>(std::lround(t * span));
                    return static_cast<uint32_t>(std::clamp(scaled, dev->axis_min, dev->axis_max));
                };
                if (pad) {
                    int16_t lt_raw = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER);
                    int16_t rt_raw = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
                    mem_w32(pdata + 0,  scale_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX)));
                    mem_w32(pdata + 4,  scale_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY)));
                    mem_w32(pdata + 8,  scale_axis(lt_raw));
                    mem_w32(pdata + 12, scale_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX)));
                    mem_w32(pdata + 16, scale_axis(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY)));
                    mem_w32(pdata + 20, scale_axis(rt_raw));
                    // rglSlider[0..1] scaled to [axis_min, axis_max] for Burnout's DIJOYSTATE2 trigger/pedal reads
                    mem_w32(pdata + 24, scale_trigger(lt_raw));
                    mem_w32(pdata + 28, scale_trigger(rt_raw));
                    uint32_t pov = 0xFFFFFFFFu;
                    bool up = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP);
                    bool dn = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
                    bool lt = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
                    bool rt = SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
                    if (up && rt) pov = 4500; else if (up && lt) pov = 31500;
                    else if (dn && rt) pov = 13500; else if (dn && lt) pov = 22500;
                    else if (up) pov = 0; else if (rt) pov = 9000;
                    else if (dn) pov = 18000; else if (lt) pov = 27000;
                    mem_w32(pdata + 32, pov);
                    mem_w32(pdata + 36, 0xFFFFFFFFu);
                    mem_w32(pdata + 40, 0xFFFFFFFFu);
                    mem_w32(pdata + 44, 0xFFFFFFFFu);
                    const SDL_GamepadButton bmap[] = {
                        SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                        SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH,
                        SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
                        SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START,
                        SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK
                    };
                    for (size_t i = 0; i < std::size(bmap); ++i) {
                        if (SDL_GetGamepadButton(pad, bmap[i])) g_mem[pdata + 48 + i] = 0x80u;
                    }
                } else {
                    for (int a = 0; a < 6; ++a) mem_w32(pdata + a * 4, static_cast<uint32_t>(center));
                    mem_w32(pdata + 24, static_cast<uint32_t>(dev->axis_min));
                    mem_w32(pdata + 28, static_cast<uint32_t>(dev->axis_min));
                    for (int p = 0; p < 4; ++p) mem_w32(pdata + 32 + p * 4, 0xFFFFFFFFu);
                }
            } else if (dev->kind == DiDevKind::Joystick && cb >= 80) {
                g.refresh_gamepads();
                SDL_Joystick* joy = (dev->slot_idx < 4) ? g.raw_joysticks[dev->slot_idx] : nullptr;
                int32_t center = (dev->axis_min + dev->axis_max) / 2;
                int32_t half = (dev->axis_max - dev->axis_min) / 2;
                auto scale_axis = [&](int16_t raw) -> uint32_t {
                    int32_t scaled = center + static_cast<int32_t>(std::lround((static_cast<double>(raw) / 32767.0) * half));
                    return static_cast<uint32_t>(std::clamp(scaled, dev->axis_min, dev->axis_max));
                };
                if (joy) {
                    int naxes = SDL_GetNumJoystickAxes(joy);
                    for (int a = 0; a < 6; ++a) {
                        int16_t v = (a < naxes) ? SDL_GetJoystickAxis(joy, a) : 0;
                        mem_w32(pdata + a * 4, scale_axis(v));
                    }
                    for (int s = 0; s < 2; ++s) {
                        int16_t v = (6 + s < naxes) ? SDL_GetJoystickAxis(joy, 6 + s) : -32768;
                        mem_w32(pdata + 24 + s * 4, scale_axis(v));
                    }
                    int nhats = SDL_GetNumJoystickHats(joy);
                    for (int h = 0; h < 4; ++h) {
                        uint32_t pov = 0xFFFFFFFFu;
                        if (h < nhats) {
                            uint8_t hv = SDL_GetJoystickHat(joy, h);
                            if (hv == SDL_HAT_UP) pov = 0;
                            else if (hv == SDL_HAT_RIGHTUP) pov = 4500;
                            else if (hv == SDL_HAT_RIGHT) pov = 9000;
                            else if (hv == SDL_HAT_RIGHTDOWN) pov = 13500;
                            else if (hv == SDL_HAT_DOWN) pov = 18000;
                            else if (hv == SDL_HAT_LEFTDOWN) pov = 22500;
                            else if (hv == SDL_HAT_LEFT) pov = 27000;
                            else if (hv == SDL_HAT_LEFTUP) pov = 31500;
                        }
                        mem_w32(pdata + 32 + h * 4, pov);
                    }
                    int nbtns = std::min(32, SDL_GetNumJoystickButtons(joy));
                    for (int b = 0; b < nbtns; ++b) {
                        if (SDL_GetJoystickButton(joy, b)) g_mem[pdata + 48 + b] = 0x80u;
                    }
                } else {
                    for (int a = 0; a < 6; ++a) mem_w32(pdata + a * 4, static_cast<uint32_t>(center));
                    mem_w32(pdata + 24, static_cast<uint32_t>(dev->axis_min));
                    mem_w32(pdata + 28, static_cast<uint32_t>(dev->axis_min));
                    for (int p = 0; p < 4; ++p) mem_w32(pdata + 32 + p * 4, 0xFFFFFFFFu);
                }
            }
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        vt[10] = th("DIDev::GetDeviceData", [](X86Context* c) {
            uint32_t pdw_io = stack_arg(c, 3);
            if (pdw_io) mem_w32(pdw_io, 0);
            ret_stdcall(c, 5, DI_OK_VAL);
        });
        vt[11] = di_stub("DIDev::SetDataFormat", 2, DI_OK_VAL);
        vt[12] = di_stub("DIDev::SetEventNotification", 2, DI_OK_VAL);
        vt[13] = di_stub("DIDev::SetCooperativeLevel", 3, DI_OK_VAL);
        vt[14] = th("DIDev::GetObjectInfo", [](X86Context* c) {
            // (this, pdidoi, dwObj, dwHow): DIPH_BYOFFSET=1, DIPH_BYID=2
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t pdidoi = stack_arg(c, 1);
            uint32_t dw_obj = stack_arg(c, 2);
            uint32_t dw_how = stack_arg(c, 3);
            if (!pdidoi) { ret_stdcall(c, 4, DIERR_INVALIDPARAM); return; }
            DiDevKind kind = DiDevKind::Keyboard;
            {
                auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
                auto it = g.devices.find(id);
                if (it == g.devices.end()) { ret_stdcall(c, 4, DIERR_OBJECTNOTFOUND); return; }
                kind = it->second->kind;
            }
            uint32_t req_sz = mem_r32(pdidoi);
            auto objs = get_device_objects(kind);
            for (const auto& obj : objs) {
                bool match = false;
                if (dw_how == 1u) { // DIPH_BYOFFSET
                    match = (obj.dw_ofs == dw_obj);
                } else if (dw_how == 2u) { // DIPH_BYID
                    match = (obj.dw_type == dw_obj) ||
                            (((obj.dw_type >> 8) & 0xFFFFu) == ((dw_obj >> 8) & 0xFFFFu) &&
                             ((obj.dw_type & 0xFFu) & (dw_obj & 0xFFu)) != 0);
                }
                if (match) {
                    bool ff_ax = (kind == DiDevKind::Gamepad || kind == DiDevKind::Joystick) && (obj.dw_ofs == 0 || obj.dw_ofs == 4);
                    write_device_object_instance_w(pdidoi, req_sz, obj, ff_ax);
                    ret_stdcall(c, 4, DI_OK_VAL);
                    return;
                }
            }
            ret_stdcall(c, 4, DIERR_OBJECTNOTFOUND);
        });
        vt[15] = th("DIDev::GetDeviceInfo", [](X86Context* c) {
            uint32_t id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t pdi = stack_arg(c, 1);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            if (pdi && g.devices.count(id)) {
                auto& dev = g.devices[id];
                if (dev->kind == DiDevKind::Keyboard) write_device_instance_w(pdi, GUID_SYSKEYBOARD_D1, GUID_SYSKEYBOARD_D1, 0x0413u, "Keyboard");
                else if (dev->kind == DiDevKind::Mouse) write_device_instance_w(pdi, GUID_SYSMOUSE_D1, GUID_SYSMOUSE_D1, 0x0212u, "Mouse");
                else if (dev->kind == DiDevKind::Joystick) {
                    uint32_t dt = dev->is_driving ? 0x0216u : 0x0214u;
                    write_device_instance_w(pdi, GUID_JOYSTICK_BASE_D1 + dev->slot_idx, dev->vidpid, dt,
                                            dev->dev_name.empty() ? "Joystick" : dev->dev_name);
                } else {
                    write_device_instance_w(pdi, GUID_GAMEPAD_BASE_D1 + dev->slot_idx, XINPUT_VIDPID_D1, 0x0215u,
                                            dev->dev_name.empty() ? "XInput Controller" : dev->dev_name);
                }
            }
            ret_stdcall(c, 2, DI_OK_VAL);
        });
        vt[16] = di_stub("DIDev::RunControlPanel", 3, DI_OK_VAL);
        vt[17] = di_stub("DIDev::Initialize", 4, DI_OK_VAL);
        vt[18] = th("DIDev::CreateEffect", [](X86Context* c) {
            uint32_t dev_id = mem_r32(stack_arg(c, 0) + 4);
            uint32_t peff = stack_arg(c, 2);
            uint32_t ppeff = stack_arg(c, 3);
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            auto eff = std::make_shared<DiEffectObj>();
            eff->id = g.next_id++;
            eff->dev_id = dev_id;
            eff->magnitude = parse_dieffect_magnitude(peff, 0u);
            g.effects[eff->id] = eff;
            if (ppeff) mem_w32(ppeff, alloc_com(g.vt_effect, eff->id));
            ret_stdcall(c, 5, DI_OK_VAL);
        });
        vt[19] = di_stub("DIDev::EnumEffects", 4, DI_OK_VAL);
        vt[20] = di_stub("DIDev::GetEffectInfo", 3, DIERR_UNSUPPORTED);
        vt[21] = di_stub("DIDev::GetForceFeedbackState", 2, DI_OK_VAL);
        vt[22] = di_stub("DIDev::SendForceFeedbackCommand", 2, DI_OK_VAL);
        vt[23] = di_stub("DIDev::EnumCreatedEffectObjects", 4, DI_OK_VAL);
        vt[24] = di_stub("DIDev::Escape", 2, DI_OK_VAL);
        vt[25] = di_stub("DIDev::Poll", 1, DI_OK_VAL);
        vt[26] = di_stub("DIDev::SendDeviceData", 5, DI_OK_VAL);
        vt[27] = di_stub("DIDev::EnumEffectsInFile", 5, DI_OK_VAL);
        vt[28] = di_stub("DIDev::WriteEffectToFile", 5, DI_OK_VAL);
        vt[29] = di_stub("DIDev::BuildActionMap", 4, DI_OK_VAL);
        vt[30] = di_stub("DIDev::SetActionMap", 4, DI_OK_VAL);
        vt[31] = di_stub("DIDev::GetImageInfo", 2, DIERR_UNSUPPORTED);
        st.vt_dev = d.create_com_vtable(vt);
    }

    // ---- IDirectInput8W (11 slots: 0..10) ----
    {
        std::vector<uint32_t> vt(11);
        vt[0] = th("DI8::QI", [](X86Context* c) {
            uint32_t self = stack_arg(c, 0);
            uint32_t ppv = stack_arg(c, 2);
            if (!ppv) { ret_stdcall(c, 3, DIERR_INVALIDPARAM); return; }
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            g.di8_ref_count++;
            mem_w32(ppv, self);
            ret_stdcall(c, 3, DI_OK_VAL);
        });
        vt[1] = th("DI8::AddRef", [](X86Context* c) {
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            ret_stdcall(c, 1, ++g.di8_ref_count);
        });
        vt[2] = th("DI8::Release", [](X86Context* c) {
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            uint32_t rc = (g.di8_ref_count > 1) ? --g.di8_ref_count : 1u;
            ret_stdcall(c, 1, rc);
        });
        vt[3] = th("DI8::CreateDevice", [](X86Context* c) {
            uint32_t rguid = stack_arg(c, 1);
            uint32_t ppdev = stack_arg(c, 2);
            uint32_t d1 = rguid ? mem_r32(rguid) : GUID_SYSKEYBOARD_D1;
            auto& g = g_inp(); std::lock_guard<std::mutex> lk(g.mtx);
            auto dev = std::make_shared<DiDeviceObj>();
            dev->id = g.next_id++;
            if (d1 == GUID_SYSMOUSE_D1) dev->kind = DiDevKind::Mouse;
            else if (d1 == GUID_SYSKEYBOARD_D1) dev->kind = DiDevKind::Keyboard;
            else if (d1 >= GUID_JOYSTICK_BASE_D1 && d1 < GUID_JOYSTICK_BASE_D1 + 4) {
                dev->kind = DiDevKind::Joystick;
                dev->slot_idx = static_cast<int>(d1 - GUID_JOYSTICK_BASE_D1);
                g.refresh_gamepads(true);
                SDL_Joystick* joy = g.raw_joysticks[dev->slot_idx];
                const char* nm = joy ? SDL_GetJoystickName(joy) : "Joystick";
                dev->dev_name = nm ? nm : "Joystick";
                dev->is_driving = is_driving_device_name(nm);
                uint16_t vid = joy ? SDL_GetJoystickVendor(joy) : 0x046Du;
                uint16_t pid = joy ? SDL_GetJoystickProduct(joy) : 0xC299u;
                dev->vidpid = (static_cast<uint32_t>(pid) << 16) | static_cast<uint32_t>(vid);
            } else {
                dev->kind = DiDevKind::Gamepad;
                dev->slot_idx = (d1 >= GUID_GAMEPAD_BASE_D1 && d1 < GUID_GAMEPAD_BASE_D1 + 4) ? static_cast<int>(d1 - GUID_GAMEPAD_BASE_D1) : 0;
                g.refresh_gamepads(true);
                SDL_Gamepad* pad = g.gamepads[dev->slot_idx];
                const char* nm = pad ? SDL_GetGamepadName(pad) : "XInput Controller";
                dev->dev_name = nm ? nm : "XInput Controller";
                dev->vidpid = XINPUT_VIDPID_D1;
            }
            g.devices[dev->id] = dev;
            uint32_t dva = alloc_com(g.vt_dev, dev->id);
            if (ppdev) mem_w32(ppdev, dva);
            ret_stdcall(c, 4, DI_OK_VAL);
        });
        vt[4] = th("DI8::EnumDevices", [](X86Context* c) {
            // (this, dwDevType, lpCallback, pvRef, dwFlags)
            uint32_t dev_type = stack_arg(c, 1) & 0xFFu;
            uint32_t cb_va = stack_arg(c, 2);
            uint32_t pv_ref = stack_arg(c, 3);
            uint32_t dw_flags = stack_arg(c, 4);
            bool ffb_only = (dw_flags & 0x00000100u) != 0; // DIEDFL_FORCEFEEDBACK
            if (cb_va) {
                uint32_t inst_va = GuestMemory::instance().heap_alloc(1120u, true);
                auto invoke_cb = [&](uint32_t guid_inst_d1, uint32_t guid_prod_d1, uint32_t dtype, const std::string& name) -> bool {
                    write_device_instance_w(inst_va, guid_inst_d1, guid_prod_d1, dtype, name);
                    X86Context sub = *c;
                    push32(&sub, pv_ref);
                    push32(&sub, inst_va);
                    push32(&sub, 0x00000000u);
                    Dispatch::instance().call_va(&sub, cb_va);
                    return sub.eax != 0; // DIENUM_CONTINUE = 1
                };
                bool cont = true;
                bool want_kbd = !ffb_only && (dev_type == 0 || dev_type == 3 || dev_type == 0x13);
                bool want_mouse = !ffb_only && (dev_type == 0 || dev_type == 2 || dev_type == 0x12);
                bool want_gc = (dev_type == 0 || dev_type == 4 || dev_type == 0x14 || dev_type == 0x15 || dev_type == 0x16);
                if (want_kbd) cont = invoke_cb(GUID_SYSKEYBOARD_D1, GUID_SYSKEYBOARD_D1, 0x0413u, "Apple Keyboard");
                if (cont && want_mouse) cont = invoke_cb(GUID_SYSMOUSE_D1, GUID_SYSMOUSE_D1, 0x0212u, "Apple Mouse");
                if (cont && want_gc) {
                    struct EnumEntry { uint32_t inst_d1; uint32_t prod_d1; uint32_t dtype; std::string name; };
                    std::vector<EnumEntry> entries;
                    {
                        auto& g = g_inp();
                        std::lock_guard<std::mutex> lk(g.mtx);
                        g.refresh_gamepads(true);
                        for (int i = 0; i < 4; ++i) {
                            if (g.gamepads[i] && (dev_type == 0 || dev_type == 4 || dev_type == 0x15)) {
                                const char* nm = SDL_GetGamepadName(g.gamepads[i]);
                                entries.push_back({GUID_GAMEPAD_BASE_D1 + i, XINPUT_VIDPID_D1, 0x0215u, nm ? nm : "Gamepad"});
                            }
                        }
                        for (int i = 0; i < 4; ++i) {
                            if (g.raw_joysticks[i]) {
                                const char* nm = SDL_GetJoystickName(g.raw_joysticks[i]);
                                uint16_t vid = SDL_GetJoystickVendor(g.raw_joysticks[i]);
                                uint16_t pid = SDL_GetJoystickProduct(g.raw_joysticks[i]);
                                uint32_t vp = (static_cast<uint32_t>(pid) << 16) | static_cast<uint32_t>(vid);
                                uint32_t dt = is_driving_device_name(nm) ? 0x0216u : 0x0214u;
                                if (dev_type == 0 || dev_type == 4 || dev_type == (dt & 0xFFu)) {
                                    entries.push_back({GUID_JOYSTICK_BASE_D1 + i, vp, dt, nm ? nm : "Joystick"});
                                }
                            }
                        }
                    }
                    for (const auto& e : entries) {
                        if (!cont) break;
                        cont = invoke_cb(e.inst_d1, e.prod_d1, e.dtype, e.name);
                    }
                }
                GuestMemory::instance().heap_free(inst_va);
            }
            ret_stdcall(c, 5, DI_OK_VAL);
        });
        vt[5] = di_stub("DI8::GetDeviceStatus", 2, DI_OK_VAL);
        vt[6] = di_stub("DI8::RunControlPanel", 3, DI_OK_VAL);
        vt[7] = di_stub("DI8::Initialize", 3, DI_OK_VAL);
        vt[8] = di_stub("DI8::FindDevice", 4, DIERR_OBJECTNOTFOUND);
        vt[9] = di_stub("DI8::EnumDevicesBySemantics", 6, DI_OK_VAL);
        vt[10] = di_stub("DI8::ConfigureDevices", 5, DI_OK_VAL);
        st.vt_di8 = d.create_com_vtable(vt);
    }
    });
}

}  // namespace

void register_input() {
    auto& d = Dispatch::instance();

    // DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter)
    d.register_import("DINPUT8.dll", "DirectInput8Create", [](X86Context* c) {
        uint32_t ppv = stack_arg(c, 3);
        build_dinput_vtables();
        auto& g = g_inp();
        std::lock_guard<std::mutex> lk(g.mtx);
        if (!g.di8_va) g.di8_va = alloc_com(g.vt_di8, 1);
        if (ppv) mem_w32(ppv, g.di8_va);
        std::fprintf(stderr, "[DINPUT8/SDL3] DirectInput8Create -> IDirectInput8W 0x%08X\n", g.di8_va);
        ret_stdcall(c, 5, DI_OK_VAL);
    });

    // XInput 1.3 Ordinal 2: XInputGetState(dwUserIndex, pState)
    d.register_import("XINPUT1_3.dll", "Ordinal_2", [](X86Context* c) {
        uint32_t idx = stack_arg(c, 0);
        uint32_t pstate = stack_arg(c, 1);
        if (idx >= 4 || !pstate) { ret_stdcall(c, 2, 1167u); return; }

        auto& g = g_inp();
        std::lock_guard<std::mutex> lk(g.mtx);
        g.refresh_gamepads();
        SDL_Gamepad* pad = g.gamepads[idx];
        if (!pad) {
            ret_stdcall(c, 2, 1167u); // ERROR_DEVICE_NOT_CONNECTED
            return;
        }
        if (!is_app_focused()) {
            if (!g.focus_rumble_cleared) {
                g.stop_all_rumble();
                g.focus_rumble_cleared = true;
            }
            uint8_t zeros[12] = {};
            if (!g.prev_xinput_valid[idx] || std::memcmp(g.prev_xinput_pad[idx], zeros, 12) != 0) {
                std::memset(g.prev_xinput_pad[idx], 0, 12);
                g.prev_xinput_valid[idx] = true;
                g.xinput_packet[idx]++;
            }
            std::memset(g_mem + pstate, 0, 16);
            mem_w32(pstate + 0, g.xinput_packet[idx]);
            ret_stdcall(c, 2, 0u);
            return;
        }
        g.focus_rumble_cleared = false;

        uint16_t btns = 0;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_UP))        btns |= 0x0001u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_DOWN))      btns |= 0x0002u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_LEFT))      btns |= 0x0004u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_DPAD_RIGHT))     btns |= 0x0008u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START))          btns |= 0x0010u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK))           btns |= 0x0020u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_STICK))     btns |= 0x0040u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_STICK))    btns |= 0x0080u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER))  btns |= 0x0100u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) btns |= 0x0200u;
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_SOUTH))          btns |= 0x1000u; // A
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_EAST))           btns |= 0x2000u; // B
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_WEST))           btns |= 0x4000u; // X
        if (SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_NORTH))          btns |= 0x8000u; // Y

        uint8_t lt = static_cast<uint8_t>(std::clamp(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) * 255 / 32767, 0, 255));
        uint8_t rt = static_cast<uint8_t>(std::clamp(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) * 255 / 32767, 0, 255));
        int16_t lx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX);
        int16_t ly = static_cast<int16_t>(std::clamp<int>(-static_cast<int>(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY)), -32768, 32767));
        int16_t rx = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
        int16_t ry = static_cast<int16_t>(std::clamp<int>(-static_cast<int>(SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY)), -32768, 32767));

        uint8_t cur_pad[12];
        std::memcpy(cur_pad + 0, &btns, 2);
        cur_pad[2] = lt;
        cur_pad[3] = rt;
        std::memcpy(cur_pad + 4, &lx, 2);
        std::memcpy(cur_pad + 6, &ly, 2);
        std::memcpy(cur_pad + 8, &rx, 2);
        std::memcpy(cur_pad + 10, &ry, 2);
        if (!g.prev_xinput_valid[idx] || std::memcmp(g.prev_xinput_pad[idx], cur_pad, 12) != 0) {
            std::memcpy(g.prev_xinput_pad[idx], cur_pad, 12);
            g.prev_xinput_valid[idx] = true;
            g.xinput_packet[idx]++;
        }

        mem_w32(pstate + 0, g.xinput_packet[idx]);
        std::memcpy(g_mem + pstate + 4, cur_pad, 12);
        ret_stdcall(c, 2, 0u); // ERROR_SUCCESS
    });

    // XInput 1.3 Ordinal 3: XInputSetState(dwUserIndex, pVibration)
    d.register_import("XINPUT1_3.dll", "Ordinal_3", [](X86Context* c) {
        uint32_t idx = stack_arg(c, 0);
        uint32_t pvib = stack_arg(c, 1);
        if (idx >= 4 || !pvib) { ret_stdcall(c, 2, 1167u); return; }
        auto& g = g_inp();
        std::lock_guard<std::mutex> lk(g.mtx);
        g.refresh_gamepads();
        SDL_Gamepad* pad = g.gamepads[idx];
        if (!pad) { ret_stdcall(c, 2, 1167u); return; }
        uint16_t lo = is_app_focused() ? mem_r16(pvib + 0) : 0u;
        uint16_t hi = is_app_focused() ? mem_r16(pvib + 2) : 0u;
        SDL_RumbleGamepad(pad, lo, hi, (lo || hi) ? 5000 : 0);
        ret_stdcall(c, 2, 0u);
    });
}

}  // namespace bp::win32
