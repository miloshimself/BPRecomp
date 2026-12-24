#pragma once

#include "x86_context.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bp {

using ThunkHandler = std::function<void(X86Context*)>;

class Dispatch {
public:
    static Dispatch& instance();

    // Populate O(1) lookup table from generated g_recomp_funcs[] and wire IAT slots in g_mem
    void init();

    // Register a Win32/DirectX API handler by DLL + function name (case-insensitive DLL)
    void register_import(const std::string& dll, const std::string& func, ThunkHandler handler);

    // Register a dynamic thunk (e.g. GetProcAddress or COM vtable method) and return its synthetic VA
    uint32_t register_com_thunk(const std::string& name, ThunkHandler handler);
    uint32_t get_or_create_proc_thunk(const std::string& dll, const std::string& func);

    // Register a statically recompiled dynamic-address function (e.g. AEMS audio modules relocated to heap)
    void register_dynamic_func(uint32_t va, BpFunc fn);

    // Lookup a recompiled guest function VA
    BpFunc lookup_func(uint32_t va) const;

    // Invoke any guest VA or synthetic thunk VA (used by CreateThread, WndProc, SEH, etc.)
    void call_va(X86Context* ctx, uint32_t va);
    void jmp_va(X86Context* ctx, uint32_t va);

    // Helper: allocate a COM object in guest memory with vtable pointing to given synthetic method thunks
    uint32_t create_com_vtable(const std::vector<uint32_t>& method_thunks);

private:
    Dispatch() = default;
};

}  // namespace bp
