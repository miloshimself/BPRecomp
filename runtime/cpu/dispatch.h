#pragma once

#include "x86_context.h"

#include <cstdint>
#include <functional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace bp {

using ThunkHandler = std::function<void(X86Context*)>;

class Dispatch {
public:
    static Dispatch& instance();

    // Populate O(1) lookup table from generated g_recomp_funcs[] and wire IAT slots in g_mem
    void init();

    // Register a Win32/DirectX API handler by DLL + function name (case-insensitive DLL)
    // Automatically routes captureless lambdas / function pointers to zero-overhead BpFunc dispatch.
    template <typename F>
    void register_import(const std::string& dll, const std::string& func, F&& fn) {
        if constexpr (std::is_convertible_v<std::decay_t<F>, BpFunc>) {
            register_import_raw(dll, func, static_cast<BpFunc>(fn));
        } else {
            register_import_fn(dll, func, ThunkHandler(std::forward<F>(fn)));
        }
    }

    // Register a dynamic thunk (e.g. GetProcAddress or COM vtable method) and return its synthetic VA
    template <typename F>
    uint32_t register_com_thunk(const std::string& name, F&& fn) {
        if constexpr (std::is_convertible_v<std::decay_t<F>, BpFunc>) {
            return register_com_thunk_raw(name, static_cast<BpFunc>(fn));
        } else {
            return register_com_thunk_fn(name, ThunkHandler(std::forward<F>(fn)));
        }
    }

    void register_import_fn(const std::string& dll, const std::string& func, ThunkHandler handler);
    void register_import_raw(const std::string& dll, const std::string& func, BpFunc raw_fn);
    uint32_t register_com_thunk_fn(const std::string& name, ThunkHandler handler);
    uint32_t register_com_thunk_raw(const std::string& name, BpFunc raw_fn);
    uint32_t get_or_create_proc_thunk(const std::string& dll, const std::string& func);

    // Register a statically recompiled dynamic-address function (e.g. AEMS audio modules relocated to heap)
    void register_dynamic_func(uint32_t va, BpFunc fn);

    // Lookup a recompiled guest function VA
    BpFunc lookup_func(uint32_t va) const;

    // Replace a .text function entry in the indirect dispatch table (returns previous BpFunc)
    BpFunc override_text_func(uint32_t va, BpFunc replacement);

    // Invoke any guest VA or synthetic thunk VA (used by CreateThread, WndProc, SEH, etc.)
    void call_va(X86Context* ctx, uint32_t va);
    void jmp_va(X86Context* ctx, uint32_t va);

    // Helper: allocate a COM object in guest memory with vtable pointing to given synthetic method thunks
    uint32_t create_com_vtable(const std::vector<uint32_t>& method_thunks);

private:
    Dispatch() = default;
};

}  // namespace bp
