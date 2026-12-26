#include "vfs.h"
#include "win32_common.h"
#include "webcam_avfoundation.h"

#include <CommonCrypto/CommonDigest.h>
#include <Security/SecRandom.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <uuid/uuid.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <map>

namespace bp::win32 {

namespace fs = std::filesystem;

namespace {

struct RegValue {
    uint32_t type = 1u; // REG_SZ
    std::vector<uint8_t> data;
};

std::mutex g_reg_mtx;
std::map<std::string, std::map<std::string, RegValue>> g_registry;
bool g_reg_inited = false;

std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

RegValue make_reg_sz(const std::string& s) {
    RegValue v;
    v.type = 1u;
    v.data.assign(s.begin(), s.end());
    v.data.push_back(0);
    return v;
}

std::string resolve_reg_key_path(uint32_t hkey_va, const std::string& sub_raw) {
    std::string sub = to_lower(sub_raw);
    while (!sub.empty() && sub.front() == '\\') sub.erase(sub.begin());
    while (!sub.empty() && sub.back() == '\\') sub.pop_back();
    if (hkey_va < 0x80000000u) {
        if (auto ph = HandleTable::instance().get(hkey_va)) {
            if (ph->kind == HandleKind::RegKey && !ph->reg_path.empty()) {
                return sub.empty() ? ph->reg_path : (ph->reg_path + "\\" + sub);
            }
        }
    }
    return sub;
}

void ensure_registry() {
    if (g_reg_inited) return;
    g_reg_inited = true;
    std::string base = "software\\ea games\\burnout(tm) paradise the ultimate box";
    g_registry[base]["install dir"] = make_reg_sz("C:\\BurnoutParadise\\");
    g_registry[base]["language"] = make_reg_sz("English");
    g_registry[base]["locale"] = make_reg_sz("en_US");
    g_registry[base]["cd drive"] = make_reg_sz("C:\\");
    std::string ea = "software\\electronic arts\\ea games\\burnout(tm) paradise the ultimate box\\ergc";
    g_registry[ea][""] = make_reg_sz("BPUB-MACOS-RECOMP-0000");
}

// Minimal WMI COM bridge so Burnout's IsXInputDevice (func_007EA300) recognizes
// SDL gamepads (VID_045E&PID_028E&IG_00) and activates native XInput + rumble!
constexpr uint8_t kCLSID_WbemLocator[16] = {
    0x11, 0xF8, 0x90, 0x45, 0x3A, 0x1D, 0xD0, 0x11,
    0x89, 0x1F, 0x00, 0xAA, 0x00, 0x4B, 0x2E, 0x24
};
std::once_flag g_wmi_once;
uint32_t g_vt_wbem_locator = 0;
uint32_t g_vt_wbem_services = 0;
uint32_t g_vt_wbem_enum = 0;
uint32_t g_vt_wbem_obj = 0;
uint32_t g_singleton_wbem_loc = 0;
uint32_t g_singleton_wbem_svc = 0;
uint32_t g_singleton_wbem_obj = 0;
std::mutex g_wmi_mtx;
std::unordered_map<uint32_t, bool> g_wmi_enum_done;

uint32_t alloc_wmi_bstr(const std::string& s) {
    uint32_t n = static_cast<uint32_t>(s.size());
    uint32_t b = GuestMemory::instance().heap_alloc(4u + (n + 1u) * 2u, true);
    if (!b) return 0u;
    mem_w32(b, n * 2u);
    write_guest_wstr(b + 4u, n + 1u, s);
    return b + 4u;
}

void init_wmi_vtables() {
    std::call_once(g_wmi_once, []() {
        auto& d = Dispatch::instance();
        auto stub_qi = d.register_com_thunk("WMI::QI", [](X86Context* c) {
            uint32_t ppv = stack_arg(c, 2);
            if (ppv) mem_w32(ppv, 0);
            ret_stdcall(c, 3, 0x80004002u); // E_NOINTERFACE
        });
        auto stub_ok = d.register_com_thunk("WMI::StubOK", [](X86Context* c) { ret_stdcall(c, 1, 0u); });
        auto stub_rel = d.register_com_thunk("WMI::Release", [](X86Context* c) {
            uint32_t self = stack_arg(c, 0);
            if (self && self != g_singleton_wbem_loc && self != g_singleton_wbem_svc && self != g_singleton_wbem_obj) {
                bool was_enum = false;
                {
                    std::lock_guard<std::mutex> lk(g_wmi_mtx);
                    was_enum = (g_wmi_enum_done.erase(self) > 0);
                }
                if (was_enum) GuestMemory::instance().heap_free(self);
            }
            ret_stdcall(c, 1, 0u);
        });
        auto make_vt = [&](uint32_t n) {
            uint32_t vt = GuestMemory::instance().alloc_com_mem(n * 4u, 16u);
            for (uint32_t i = 0; i < n; ++i) mem_w32(vt + i * 4u, stub_ok);
            mem_w32(vt + 0x00, stub_qi);
            mem_w32(vt + 0x08, stub_rel);
            return vt;
        };

        // IWbemClassObject (slot 4 = Get(this, wszName, lFlags, pVal, pType, plFlavor))
        g_vt_wbem_obj = make_vt(8);
        mem_w32(g_vt_wbem_obj + 0x10, d.register_com_thunk("IWbemClassObject::Get", [](X86Context* c) {
            std::string prop = to_lower(read_guest_wstr_utf8(stack_arg(c, 1)));
            uint32_t pval = stack_arg(c, 3);
            if (pval && prop == "deviceid") {
                std::memset(g_mem + pval, 0, 16);
                mem_w16(pval + 0, 8u); // VT_BSTR
                mem_w32(pval + 8, alloc_wmi_bstr("HID\\VID_045E&PID_028E&IG_00"));
                ret_stdcall(c, 6, 0u);
                return;
            }
            ret_stdcall(c, 6, 0x80041002u); // WBEM_E_NOT_FOUND
        }));

        // IEnumWbemClassObject (slot 4 = Next(this, lTimeout, uCount, apObjects, puReturned))
        g_vt_wbem_enum = make_vt(8);
        mem_w32(g_vt_wbem_enum + 0x10, d.register_com_thunk("IEnumWbemClassObject::Next", [](X86Context* c) {
            uint32_t self = stack_arg(c, 0);
            uint32_t ucount = stack_arg(c, 2);
            uint32_t apobjs = stack_arg(c, 3);
            uint32_t puret = stack_arg(c, 4);
            std::lock_guard<std::mutex> lk(g_wmi_mtx);
            if (!g_wmi_enum_done[self] && ucount >= 1 && apobjs) {
                g_wmi_enum_done[self] = true;
                mem_w32(apobjs, g_singleton_wbem_obj);
                if (puret) mem_w32(puret, 1u);
                ret_stdcall(c, 5, 0u); // WBEM_S_NO_ERROR
                return;
            }
            if (puret) mem_w32(puret, 0u);
            ret_stdcall(c, 5, 1u); // WBEM_S_FALSE
        }));

        // IWbemServices (slot 18 = CreateInstanceEnum(this, strFilter, lFlags, pCtx, ppEnum))
        g_vt_wbem_services = make_vt(24);
        mem_w32(g_vt_wbem_services + 0x48, d.register_com_thunk("IWbemServices::CreateInstanceEnum", [](X86Context* c) {
            std::string cls = to_lower(read_guest_wstr_utf8(stack_arg(c, 1)));
            uint32_t ppenum = stack_arg(c, 4);
            if (ppenum) mem_w32(ppenum, 0);
            if (ppenum && cls == "win32_pnpentity") {
                uint32_t en = GuestMemory::instance().heap_alloc(16u, true);
                if (!en) { ret_stdcall(c, 5, 0x8007000Eu); return; }
                mem_w32(en, g_vt_wbem_enum);
                {
                    std::lock_guard<std::mutex> lk(g_wmi_mtx);
                    g_wmi_enum_done[en] = false;
                }
                mem_w32(ppenum, en);
                ret_stdcall(c, 5, 0u);
                return;
            }
            ret_stdcall(c, 5, 0x80041002u);
        }));

        // IWbemLocator (slot 3 = ConnectServer(this, ns, user, pw, loc, flags, auth, ctx, ppNamespace))
        g_vt_wbem_locator = make_vt(4);
        mem_w32(g_vt_wbem_locator + 0x0C, d.register_com_thunk("IWbemLocator::ConnectServer", [](X86Context* c) {
            uint32_t ppns = stack_arg(c, 8);
            if (!ppns) { ret_stdcall(c, 9, 0x80004003u); return; }
            mem_w32(ppns, g_singleton_wbem_svc);
            ret_stdcall(c, 9, 0u);
        }));

        g_singleton_wbem_loc = GuestMemory::instance().alloc_com_mem(16u, 16u);
        mem_w32(g_singleton_wbem_loc, g_vt_wbem_locator);
        g_singleton_wbem_svc = GuestMemory::instance().alloc_com_mem(16u, 16u);
        mem_w32(g_singleton_wbem_svc, g_vt_wbem_services);
        g_singleton_wbem_obj = GuestMemory::instance().alloc_com_mem(16u, 16u);
        mem_w32(g_singleton_wbem_obj, g_vt_wbem_obj);
    });
}

}  // namespace

void register_advapi_shell_com() {
    auto& d = Dispatch::instance();
    auto adv = [&](const char* n, auto&& h) { d.register_import("ADVAPI32.dll", n, std::forward<decltype(h)>(h)); };
    auto sh  = [&](const char* n, auto&& h) { d.register_import("SHELL32.dll", n, std::forward<decltype(h)>(h)); };
    auto ole = [&](const char* n, auto&& h) { d.register_import("ole32.dll", n, std::forward<decltype(h)>(h)); };
    auto oa  = [&](const char* n, auto&& h) { d.register_import("OLEAUT32.dll", n, std::forward<decltype(h)>(h)); };

    // ---- ADVAPI32: Registry ----
    adv("RegOpenKeyExA", [](X86Context* c) {
        std::string sub = resolve_reg_key_path(stack_arg(c, 0), read_guest_cstr(stack_arg(c, 1)));
        uint32_t out_va = stack_arg(c, 4);
        std::lock_guard<std::mutex> lk(g_reg_mtx);
        ensure_registry();
        if (g_registry.count(sub)) {
            auto h = std::make_shared<WinHandle>();
            h->kind = HandleKind::RegKey;
            h->reg_path = sub;
            if (out_va) mem_w32(out_va, HandleTable::instance().alloc(h));
            ret_stdcall(c, 5, 0); // ERROR_SUCCESS
            return;
        }
        ret_stdcall(c, 5, 2); // ERROR_FILE_NOT_FOUND
    });
    adv("RegCreateKeyExA", [](X86Context* c) {
        std::string sub = resolve_reg_key_path(stack_arg(c, 0), read_guest_cstr(stack_arg(c, 1)));
        uint32_t out_va = stack_arg(c, 7), disp_va = stack_arg(c, 8);
        std::lock_guard<std::mutex> lk(g_reg_mtx);
        ensure_registry();
        bool existed = g_registry.count(sub) != 0;
        (void)g_registry[sub];
        auto h = std::make_shared<WinHandle>();
        h->kind = HandleKind::RegKey;
        h->reg_path = sub;
        if (out_va) mem_w32(out_va, HandleTable::instance().alloc(h));
        if (disp_va) mem_w32(disp_va, existed ? 2u : 1u);
        ret_stdcall(c, 9, 0);
    });
    adv("RegQueryValueExA", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        std::string val_nm = to_lower(read_guest_cstr(stack_arg(c, 1)));
        uint32_t type_va = stack_arg(c, 3), data_va = stack_arg(c, 4), cb_va = stack_arg(c, 5);
        if (!h || h->kind != HandleKind::RegKey) { ret_stdcall(c, 6, 2); return; }
        std::lock_guard<std::mutex> lk(g_reg_mtx);
        ensure_registry();
        auto kit = g_registry.find(h->reg_path);
        if (kit == g_registry.end()) { ret_stdcall(c, 6, 2); return; }
        auto vit = kit->second.find(val_nm);
        if (vit == kit->second.end()) { ret_stdcall(c, 6, 2); return; }
        const RegValue& rv = vit->second;
        if (type_va) mem_w32(type_va, rv.type);
        uint32_t need = static_cast<uint32_t>(rv.data.size());
        uint32_t cap = cb_va ? mem_r32(cb_va) : 0;
        if (cb_va) mem_w32(cb_va, need);
        if (data_va) {
            if (cap < need) { ret_stdcall(c, 6, 234u); return; } // ERROR_MORE_DATA
            if (need > 0) std::memcpy(g_mem + data_va, rv.data.data(), need);
        }
        ret_stdcall(c, 6, 0);
    });
    adv("RegSetValueExA", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        std::string val_nm = to_lower(read_guest_cstr(stack_arg(c, 1)));
        uint32_t type = stack_arg(c, 3), data_va = stack_arg(c, 4), cb = stack_arg(c, 5);
        if (h && h->kind == HandleKind::RegKey && data_va && cb > 0) {
            std::lock_guard<std::mutex> lk(g_reg_mtx);
            ensure_registry();
            RegValue rv;
            rv.type = type;
            rv.data.assign(g_mem + data_va, g_mem + data_va + cb);
            if ((type == 1u || type == 2u) && (rv.data.empty() || rv.data.back() != 0)) {
                rv.data.push_back(0);
            }
            g_registry[h->reg_path][val_nm] = std::move(rv);
        }
        ret_stdcall(c, 6, 0);
    });
    adv("RegCloseKey", [](X86Context* c) {
        HandleTable::instance().close(stack_arg(c, 0));
        ret_stdcall(c, 1, 0);
    });
    adv("RegDeleteValueA", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        std::string val_nm = to_lower(read_guest_cstr(stack_arg(c, 1)));
        if (h && h->kind == HandleKind::RegKey) {
            std::lock_guard<std::mutex> lk(g_reg_mtx);
            auto kit = g_registry.find(h->reg_path);
            if (kit != g_registry.end() && kit->second.erase(val_nm) > 0) {
                ret_stdcall(c, 2, 0);
                return;
            }
        }
        ret_stdcall(c, 2, 2); // ERROR_FILE_NOT_FOUND
    });
    adv("RegDeleteKeyA", [](X86Context* c) {
        std::string sub = resolve_reg_key_path(stack_arg(c, 0), read_guest_cstr(stack_arg(c, 1)));
        std::lock_guard<std::mutex> lk(g_reg_mtx);
        ret_stdcall(c, 2, g_registry.erase(sub) ? 0u : 2u);
    });
    adv("RegQueryInfoKeyA", [](X86Context* c) {
        // Zero all non-null DWORD / FILETIME out-pointers so callers never see uninitialized stack garbage
        for (uint32_t idx : {2u, 4u, 5u, 6u, 7u, 8u, 9u, 10u}) {
            uint32_t p = stack_arg(c, idx);
            if (p) mem_w32(p, 0);
        }
        uint32_t pft = stack_arg(c, 11);
        if (pft) mem_w64(pft, 0);
        ret_stdcall(c, 12, 0);
    });
    adv("RegEnumKeyExA", [](X86Context* c) { ret_stdcall(c, 8, 259); }); // ERROR_NO_MORE_ITEMS

    // ---- ADVAPI32: Crypto ----
    adv("CryptAcquireContextA", [](X86Context* c) {
        uint32_t out = stack_arg(c, 0);
        auto h = std::make_shared<WinHandle>();
        h->kind = HandleKind::CryptProv;
        if (out) mem_w32(out, HandleTable::instance().alloc(h));
        ret_stdcall(c, 5, 1);
    });
    adv("CryptReleaseContext", [](X86Context* c) { HandleTable::instance().close(stack_arg(c, 0)); ret_stdcall(c, 2, 1); });
    adv("CryptGenRandom", [](X86Context* c) {
        uint32_t len = stack_arg(c, 1), buf = stack_arg(c, 2);
        if (buf && len) (void)SecRandomCopyBytes(kSecRandomDefault, len, g_mem + buf);
        ret_stdcall(c, 3, 1);
    });
    adv("CryptCreateHash", [](X86Context* c) {
        uint32_t alg = stack_arg(c, 1), out = stack_arg(c, 4);
        auto h = std::make_shared<WinHandle>();
        h->kind = HandleKind::CryptHash;
        h->hash_alg = alg;
        if (out) mem_w32(out, HandleTable::instance().alloc(h));
        ret_stdcall(c, 5, 1);
    });
    adv("CryptHashData", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        uint32_t data = stack_arg(c, 1), len = stack_arg(c, 2);
        if (h && data && len) {
            std::lock_guard<std::mutex> lk(h->mtx);
            h->hash_data.insert(h->hash_data.end(), g_mem + data, g_mem + data + len);
        }
        ret_stdcall(c, 4, 1);
    });
    adv("CryptGetHashParam", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        uint32_t param = stack_arg(c, 1), data = stack_arg(c, 2), len_va = stack_arg(c, 3);
        if (!h) { ret_stdcall(c, 5, 0); return; }
        std::lock_guard<std::mutex> lk(h->mtx);
        bool is_sha1 = (h->hash_alg == 0x8004u);
        uint32_t dlen = is_sha1 ? 20u : 16u;
        if (param == 4) { // HP_HASHSIZE
            if (data) mem_w32(data, dlen);
            if (len_va) mem_w32(len_va, 4);
            ret_stdcall(c, 5, 1);
            return;
        }
        if (param == 2) { // HP_HASHVAL
            uint32_t cap = len_va ? mem_r32(len_va) : dlen;
            if (len_va) mem_w32(len_va, dlen);
            if (data && cap < dlen) {
                set_last_error(c, 234u); // ERROR_MORE_DATA
                ret_stdcall(c, 5, 0);
                return;
            }
            if (data) {
                uint8_t digest[20]{};
                if (is_sha1) {
                    CC_SHA1(h->hash_data.data(), static_cast<CC_LONG>(h->hash_data.size()), digest);
                } else {
                    #pragma clang diagnostic push
                    #pragma clang diagnostic ignored "-Wdeprecated-declarations"
                    CC_MD5(h->hash_data.data(), static_cast<CC_LONG>(h->hash_data.size()), digest);
                    #pragma clang diagnostic pop
                }
                std::memcpy(g_mem + data, digest, dlen);
            }
            ret_stdcall(c, 5, 1);
            return;
        }
        ret_stdcall(c, 5, 0);
    });
    adv("CryptDestroyHash", [](X86Context* c) { HandleTable::instance().close(stack_arg(c, 0)); ret_stdcall(c, 1, 1); });

    // ---- SHELL32 ----
    sh("SHGetSpecialFolderPathA", [](X86Context* c) {
        uint32_t buf = stack_arg(c, 1);
        write_guest_cstr(buf, 260, VFS::instance().save_root());
        ret_stdcall(c, 4, 1);
    });
    sh("SHGetSpecialFolderPathW", [](X86Context* c) {
        uint32_t buf = stack_arg(c, 1);
        write_guest_wstr(buf, 260, VFS::instance().save_root());
        ret_stdcall(c, 4, 1);
    });
    sh("SHGetFolderPathA", [](X86Context* c) {
        uint32_t buf = stack_arg(c, 4);
        write_guest_cstr(buf, 260, VFS::instance().save_root());
        ret_stdcall(c, 5, 0); // S_OK
    });
    sh("SHCreateDirectoryExA", [](X86Context* c) {
        std::error_code ec;
        fs::create_directories(VFS::instance().resolve_path(read_guest_cstr(stack_arg(c, 1)), true), ec);
        ret_stdcall(c, 3, 0);
    });
    sh("ShellExecuteA", [](X86Context* c) { ret_stdcall(c, 6, 33); });
    sh("ShellExecuteExA", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    sh("SHFileOperationA", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    sh("ExtractIconA", [](X86Context* c) { ret_stdcall(c, 3, 0); });

    // ---- ole32 / COM ----
    ole("CoInitialize", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    ole("CoInitializeEx", [](X86Context* c) { ret_stdcall(c, 2, 0); });
    ole("CoUninitialize", [](X86Context* c) { ret_stdcall(c, 0, 0); });
    ole("OleInitialize", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    ole("OleUninitialize", [](X86Context* c) { ret_stdcall(c, 0, 0); });
    ole("OleLockRunning", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    ole("CoInitializeSecurity", [](X86Context* c) { ret_stdcall(c, 9, 0); });
    ole("CoSetProxyBlanket", [](X86Context* c) { ret_stdcall(c, 8, 0); });
    ole("CoFreeUnusedLibraries", [](X86Context* c) { ret_stdcall(c, 0, 0); });
    ole("CoTaskMemAlloc", [](X86Context* c) { ret_stdcall(c, 1, GuestMemory::instance().heap_alloc(stack_arg(c, 0), true)); });
    ole("CoTaskMemRealloc", [](X86Context* c) { ret_stdcall(c, 2, GuestMemory::instance().heap_realloc(stack_arg(c, 0), stack_arg(c, 1), false)); });
    ole("CoTaskMemFree", [](X86Context* c) { GuestMemory::instance().heap_free(stack_arg(c, 0)); ret_stdcall(c, 1, 0); });
    ole("CoCreateGuid", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        if (va) { uuid_t u; uuid_generate(u); std::memcpy(g_mem + va, u, 16); }
        ret_stdcall(c, 1, 0);
    });
    ole("CoCreateInstance", [](X86Context* c) {
        uint32_t clsid_va = stack_arg(c, 0);
        uint32_t iid_va = stack_arg(c, 3);
        uint32_t out_va = stack_arg(c, 4);
        if (out_va) mem_w32(out_va, 0);
        if (clsid_va && iid_va) {
            uint32_t com_va = 0;
            uint32_t hr = 0x80040154u;
            if (bp::video::try_co_create_webcam_instance(g_mem + clsid_va, g_mem + iid_va, &com_va, &hr)) {
                if (out_va) mem_w32(out_va, com_va);
                ret_stdcall(c, 5, hr);
                return;
            }
            if (std::memcmp(g_mem + clsid_va, kCLSID_WbemLocator, 16) == 0) {
                init_wmi_vtables();
                if (out_va) mem_w32(out_va, g_singleton_wbem_loc);
                ret_stdcall(c, 5, 0u);
                return;
            }
        }
        // WMI, WebBrowser, etc. -> return REGDB_E_CLASSNOTREG cleanly
        ret_stdcall(c, 5, 0x80040154u); // REGDB_E_CLASSNOTREG
    });
    ole("CoGetClassObject", [](X86Context* c) {
        uint32_t out_va = stack_arg(c, 4);
        if (out_va) mem_w32(out_va, 0);
        ret_stdcall(c, 5, 0x80040154u);
    });
    ole("CLSIDFromProgID", [](X86Context* c) { ret_stdcall(c, 2, 0x800401F3u); });
    ole("CLSIDFromString", [](X86Context* c) { ret_stdcall(c, 2, 0x800401F3u); });
    ole("StringFromGUID2", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    ole("CreateStreamOnHGlobal", [](X86Context* c) { ret_stdcall(c, 3, 0x80004005u); });

    // ---- OLEAUT32 (Ordinals) ----
    oa("Ordinal_2", [](X86Context* c) { // SysAllocString
        uint32_t src = stack_arg(c, 0);
        if (!src) { ret_stdcall(c, 1, 0u); return; }
        uint32_t len = 0;
        while (len < 65535u && mem_r16(src + len * 2u) != 0u) ++len;
        uint32_t byte_len = len * 2u;
        uint32_t b = GuestMemory::instance().heap_alloc(4u + byte_len + 2u, true);
        if (!b) { ret_stdcall(c, 1, 0u); return; }
        mem_w32(b, byte_len);
        if (byte_len) std::memcpy(g_mem + b + 4u, g_mem + src, byte_len);
        mem_w16(b + 4u + byte_len, 0u);
        ret_stdcall(c, 1, b + 4u);
    });
    oa("Ordinal_4", [](X86Context* c) { // SysAllocStringLen
        uint32_t src = stack_arg(c, 0), len = stack_arg(c, 1);
        uint32_t b = GuestMemory::instance().heap_alloc(4 + (len + 1) * 2, true);
        if (!b) { ret_stdcall(c, 2, 0u); return; }
        mem_w32(b, len * 2);
        if (src && len) std::memcpy(g_mem + b + 4, g_mem + src, len * 2);
        ret_stdcall(c, 2, b + 4);
    });
    oa("Ordinal_6", [](X86Context* c) { // SysFreeString
        uint32_t b = stack_arg(c, 0);
        if (b >= 4) GuestMemory::instance().heap_free(b - 4);
        ret_stdcall(c, 1, 0);
    });
    oa("Ordinal_7", [](X86Context* c) { // SysStringLen
        uint32_t b = stack_arg(c, 0);
        ret_stdcall(c, 1, (b >= 4) ? (mem_r32(b - 4) / 2u) : 0u);
    });
    oa("Ordinal_149", [](X86Context* c) { // SysStringByteLen
        uint32_t b = stack_arg(c, 0);
        ret_stdcall(c, 1, (b >= 4) ? mem_r32(b - 4) : 0u);
    });
    oa("Ordinal_8", [](X86Context* c) { // VariantInit
        uint32_t v = stack_arg(c, 0);
        if (v) std::memset(g_mem + v, 0, 16);
        ret_stdcall(c, 1, 0);
    });
    oa("Ordinal_9", [](X86Context* c) { // VariantClear
        uint32_t v = stack_arg(c, 0);
        if (v) {
            uint16_t vt = mem_r16(v);
            if (vt == 8u) { // VT_BSTR
                uint32_t b = mem_r32(v + 8);
                if (b >= 4) GuestMemory::instance().heap_free(b - 4);
            }
            std::memset(g_mem + v, 0, 16);
        }
        ret_stdcall(c, 1, 0);
    });
    oa("Ordinal_19", [](X86Context* c) { ret_stdcall(c, 3, 0x80004005u); });  // SafeArrayGetUBound(psa, nDim, plUbound)
    oa("Ordinal_20", [](X86Context* c) { ret_stdcall(c, 3, 0x80004005u); });
    oa("Ordinal_25", [](X86Context* c) { ret_stdcall(c, 3, 0x80004005u); });
    oa("Ordinal_161", [](X86Context* c) { ret_stdcall(c, 2, 0x80004005u); });
    oa("Ordinal_162", [](X86Context* c) { ret_stdcall(c, 5, 0x80004005u); });
    oa("Ordinal_277", [](X86Context* c) { ret_stdcall(c, 4, 0x80004005u); });
    oa("Ordinal_420", [](X86Context* c) { ret_stdcall(c, 3, 0x80004005u); });  // OleCreateFontIndirect(lpFontDesc, riid, lplpvObj)

    // ---- RPCRT4 / POWRPROF / NETAPI32 / Secur32 / CRYPT32 ----
    d.register_import("RPCRT4.dll", "UuidToStringA", [](X86Context* c) {
        uint32_t uuid_va = stack_arg(c, 0);
        uint32_t out = stack_arg(c, 1);
        char buf[40] = "00000000-0000-0000-0000-000000000000";
        if (uuid_va) {
            uint32_t d1 = mem_r32(uuid_va + 0);
            uint16_t d2 = mem_r16(uuid_va + 4);
            uint16_t d3 = mem_r16(uuid_va + 6);
            const uint8_t* d4 = g_mem + uuid_va + 8;
            std::snprintf(buf, sizeof(buf),
                          "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                          d1, d2, d3, d4[0], d4[1], d4[2], d4[3], d4[4], d4[5], d4[6], d4[7]);
        }
        if (out) {
            uint32_t str_va = GuestMemory::instance().heap_alloc(40u, true);
            if (!str_va) { mem_w32(out, 0); ret_stdcall(c, 2, 14u); return; }
            write_guest_cstr(str_va, 40u, buf);
            mem_w32(out, str_va);
        }
        ret_stdcall(c, 2, 0);
    });
    d.register_import("RPCRT4.dll", "RpcStringFreeA", [](X86Context* c) {
        uint32_t ppstr = stack_arg(c, 0);
        if (ppstr) {
            uint32_t p = mem_r32(ppstr);
            if (p) {
                GuestMemory::instance().heap_free(p);
                mem_w32(ppstr, 0);
            }
        }
        ret_stdcall(c, 1, 0);
    });
    d.register_import("POWRPROF.dll", "GetPwrCapabilities", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        if (va) std::memset(g_mem + va, 0, 76);
        ret_stdcall(c, 1, 1);
    });
    d.register_import("NETAPI32.dll", "Netbios", [](X86Context* c) {
        uint32_t ncb_va = stack_arg(c, 0);
        if (ncb_va) {
            uint8_t cmd = g_mem[ncb_va + 0] & 0x7Fu; // strip ASYNCH (0x80)
            uint32_t buf_va = mem_r32(ncb_va + 4);
            uint16_t buf_len = mem_r16(ncb_va + 8);
            if (cmd == 0x37u && buf_va && buf_len >= 2) {
                // NCBENUM: 1 adapter (lana 0)
                g_mem[buf_va + 0] = 1;
                g_mem[buf_va + 1] = 0;
            } else if (cmd == 0x33u && buf_va && buf_len >= 6) {
                // NCBASTAT: populate ADAPTER_STATUS::adapter_address[6] with real NIC MAC
                static uint8_t s_mac[6] = {0x02, 0x42, 0x50, 0x4D, 0x41, 0x43};
                static std::once_flag s_mac_once;
                std::call_once(s_mac_once, []() {
                    struct ifaddrs* ifa = nullptr;
                    if (::getifaddrs(&ifa) == 0 && ifa) {
                        bool got_any = false;
                        for (struct ifaddrs* p = ifa; p; p = p->ifa_next) {
                            if (!p->ifa_addr || p->ifa_addr->sa_family != AF_LINK) continue;
                            if (p->ifa_flags & IFF_LOOPBACK) continue;
                            const auto* sdl = reinterpret_cast<const struct sockaddr_dl*>(p->ifa_addr);
                            if (sdl->sdl_alen != 6) continue;
                            const uint8_t* addr = reinterpret_cast<const uint8_t*>(LLADDR(sdl));
                            bool nonzero = false;
                            for (int i = 0; i < 6; ++i) if (addr[i] != 0) nonzero = true;
                            if (!nonzero) continue;
                            bool is_en0 = (p->ifa_name && std::strcmp(p->ifa_name, "en0") == 0);
                            if (is_en0 || !got_any) {
                                std::memcpy(s_mac, addr, 6);
                                got_any = true;
                                if (is_en0) break;
                            }
                        }
                        ::freeifaddrs(ifa);
                    }
                });
                std::memset(g_mem + buf_va, 0, buf_len);
                std::memcpy(g_mem + buf_va, s_mac, 6);
            }
            g_mem[ncb_va + 1] = 0;  // ncb_retcode = NRC_GOODRET
            g_mem[ncb_va + 49] = 0; // ncb_cmd_cplt = NRC_GOODRET
        }
        ret_stdcall(c, 1, 0);
    });

    // Secur32 & CRYPT32 (MassiveAdClient3 / defunct EA HTTPS -> clean failure)
    auto sec = [&](const char* n, uint32_t nargs) {
        d.register_import("Secur32.dll", n, [nargs](X86Context* c) {
            ret_stdcall(c, nargs, 0x80090302u); // SEC_E_UNSUPPORTED_FUNCTION
        });
    };
    sec("AcquireCredentialsHandleA", 9);
    sec("InitializeSecurityContextA", 12);
    sec("EncryptMessage", 4);
    sec("DecryptMessage", 4);
    sec("QueryContextAttributesA", 3);
    sec("ApplyControlToken", 2);
    sec("DeleteSecurityContext", 1);
    sec("FreeCredentialsHandle", 1);
    sec("FreeContextBuffer", 1);

    d.register_import("CRYPT32.dll", "CertGetCertificateChain", [](X86Context* c) { ret_stdcall(c, 8, 0); });
    d.register_import("CRYPT32.dll", "CertVerifyCertificateChainPolicy", [](X86Context* c) { ret_stdcall(c, 4, 0); });
    d.register_import("CRYPT32.dll", "CertFreeCertificateChain", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    d.register_import("CRYPT32.dll", "CertFreeCertificateContext", [](X86Context* c) { ret_stdcall(c, 1, 1); });
}

}  // namespace bp::win32
