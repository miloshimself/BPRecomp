#include "vfs.h"
#include "win32_common.h"

extern "C" BpFunc bp_lookup_aems_func(const uint8_t* code, uint32_t max_size, const char** out_name);

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread/qos.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <thread>

namespace bp::win32 {

namespace fs = std::filesystem;

namespace {

constexpr uint32_t INVALID_HANDLE_VAL = 0xFFFFFFFFu;
constexpr uint32_t WAIT_OBJECT_0      = 0x00000000u;
constexpr uint32_t WAIT_TIMEOUT       = 0x00000102u;
constexpr uint32_t WAIT_FAILED        = 0xFFFFFFFFu;
constexpr uint32_t INFINITE_TIMEOUT   = 0xFFFFFFFFu;

// Sharded critical sections map: guest_cs_va -> shared_ptr<recursive_mutex>
// 64 shards eliminate global contention and shared_ptr prevents UAF vs DeleteCriticalSection.
constexpr size_t kCsShards = 64;
struct CsShard {
    std::mutex mtx;
    std::unordered_map<uint32_t, std::shared_ptr<std::recursive_mutex>> map;
};
CsShard g_cs_shards[kCsShards];

inline size_t cs_shard_idx(uint32_t va) { return (va >> 4) & (kCsShards - 1); }

std::shared_ptr<std::recursive_mutex> get_or_create_cs(uint32_t va) {
    auto& sh = g_cs_shards[cs_shard_idx(va)];
    std::lock_guard<std::mutex> lk(sh.mtx);
    auto& ptr = sh.map[va];
    if (!ptr) ptr = std::make_shared<std::recursive_mutex>();
    return ptr;
}

std::shared_ptr<std::recursive_mutex> find_cs(uint32_t va) {
    auto& sh = g_cs_shards[cs_shard_idx(va)];
    std::lock_guard<std::mutex> lk(sh.mtx);
    auto it = sh.map.find(va);
    return (it != sh.map.end()) ? it->second : nullptr;
}

// Lock-free per-thread TLS/FLS storage (zero contention, zero thread-exit leak!)
constexpr uint32_t kMaxFastTlsSlots = 256;
std::mutex g_tls_alloc_mtx;
uint32_t g_next_tls_slot = 0;
std::vector<uint32_t> g_free_tls_slots;
uint32_t g_tls_slot_gen[kMaxFastTlsSlots] = {};

struct ThreadTlsStorage {
    uint32_t vals[kMaxFastTlsSlots] = {};
    uint32_t gens[kMaxFastTlsSlots] = {};
    std::unordered_map<uint32_t, uint32_t> overflow;
};
thread_local ThreadTlsStorage g_tl_tls;

uint32_t alloc_tls_slot() {
    std::lock_guard<std::mutex> lk(g_tls_alloc_mtx);
    if (!g_free_tls_slots.empty()) {
        uint32_t slot = g_free_tls_slots.back();
        g_free_tls_slots.pop_back();
        if (slot < kMaxFastTlsSlots) g_tls_slot_gen[slot]++;
        return slot;
    }
    return g_next_tls_slot++;
}

void free_tls_slot(uint32_t slot) {
    std::lock_guard<std::mutex> lk(g_tls_alloc_mtx);
    if (slot < g_next_tls_slot) {
        if (slot < kMaxFastTlsSlots) g_tls_slot_gen[slot]++;
        g_free_tls_slots.push_back(slot);
    }
}

uint32_t tls_get(uint32_t slot) {
    if (slot < kMaxFastTlsSlots) {
        uint32_t cur_gen = g_tls_slot_gen[slot];
        if (g_tl_tls.gens[slot] != cur_gen) return 0u;
        return g_tl_tls.vals[slot];
    }
    auto it = g_tl_tls.overflow.find(slot);
    return (it != g_tl_tls.overflow.end()) ? it->second : 0u;
}

void tls_set(uint32_t slot, uint32_t val) {
    if (slot < kMaxFastTlsSlots) {
        g_tl_tls.gens[slot] = g_tls_slot_gen[slot];
        g_tl_tls.vals[slot] = val;
        return;
    }
    g_tl_tls.overflow[slot] = val;
}

std::atomic<uint32_t> g_next_tid{2};
std::once_flag g_cmdline_once, g_env_a_once, g_env_w_once;
uint32_t g_cmdline_va = 0;
uint32_t g_env_a_va = 0;
uint32_t g_env_w_va = 0;

void sleep_ms_64(uint32_t ms) {
    if (ms == INFINITE_TIMEOUT) {
        for (;;) ::pause();
    }
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(ms / 1000u);
    ts.tv_nsec = static_cast<long>((ms % 1000u) * 1000000ULL);
    while (::nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

ssize_t read_all_eintr(int fd, void* buf, size_t len, bool use_off, off_t off) {
    for (;;) {
        ssize_t r = use_off ? ::pread(fd, buf, len, off) : ::read(fd, buf, len);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

ssize_t write_all_eintr(int fd, const void* buf, size_t len, bool use_off, off_t off) {
    size_t done = 0;
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    while (done < len) {
        ssize_t w = use_off ? ::pwrite(fd, p + done, len - done, off + static_cast<off_t>(done))
                            : ::write(fd, p + done, len - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            return (done > 0) ? static_cast<ssize_t>(done) : -1;
        }
        if (w == 0) break;
        done += static_cast<size_t>(w);
    }
    return static_cast<ssize_t>(done);
}

mach_timebase_info_data_t g_tb_info = [] {
    mach_timebase_info_data_t info{};
    mach_timebase_info(&info);
    return info;
}();

uint64_t now_ns() {
    uint64_t t = mach_absolute_time();
    return (t * g_tb_info.numer) / g_tb_info.denom;
}

uint64_t unix_to_filetime(time_t sec, uint32_t usec = 0) {
    // 100ns intervals since Jan 1, 1601
    constexpr uint64_t EPOCH_DIFF = 116444736000000000ULL;
    return EPOCH_DIFF + static_cast<uint64_t>(sec) * 10000000ULL + static_cast<uint64_t>(usec) * 10ULL;
}

void fill_systemtime(uint32_t va, const struct tm& tm_val, uint16_t ms) {
    if (!va) return;
    mem_w16(va + 0,  static_cast<uint16_t>(tm_val.tm_year + 1900));
    mem_w16(va + 2,  static_cast<uint16_t>(tm_val.tm_mon + 1));
    mem_w16(va + 4,  static_cast<uint16_t>(tm_val.tm_wday));
    mem_w16(va + 6,  static_cast<uint16_t>(tm_val.tm_mday));
    mem_w16(va + 8,  static_cast<uint16_t>(tm_val.tm_hour));
    mem_w16(va + 10, static_cast<uint16_t>(tm_val.tm_min));
    mem_w16(va + 12, static_cast<uint16_t>(tm_val.tm_sec));
    mem_w16(va + 14, ms);
}

bool match_wildcard(const std::string& pat_in, const std::string& str) {
    // Win32 DOS wildcard compatibility: "*.*" matches all files including extensionless ones & dirs,
    // and trailing ".*" matches optional extension.
    std::string pat = pat_in;
    if (pat == "*.*") return true;
    if (pat.size() >= 2 && pat[pat.size() - 2] == '.' && pat.back() == '*' && str.find('.') == std::string::npos) {
        pat.resize(pat.size() - 2);
    }
    size_t pi = 0, si = 0, star_p = std::string::npos, star_s = 0;
    while (si < str.size()) {
        char pc = (pi < pat.size()) ? static_cast<char>(std::tolower(static_cast<unsigned char>(pat[pi]))) : 0;
        char sc = static_cast<char>(std::tolower(static_cast<unsigned char>(str[si])));
        if (pi < pat.size() && (pc == '?' || pc == sc)) { ++pi; ++si; }
        else if (pi < pat.size() && pc == '*') { star_p = pi++; star_s = si; }
        else if (star_p != std::string::npos) { pi = star_p + 1; si = ++star_s; }
        else return false;
    }
    while (pi < pat.size() && pat[pi] == '*') ++pi;
    return pi == pat.size();
}

void fill_find_data_a(uint32_t va, const std::string& dir, const std::string& name) {
    if (!va) return;
    std::memset(g_mem + va, 0, 320);
    struct stat st{};
    std::string full = dir + "/" + name;
    if (stat(full.c_str(), &st) == 0) {
        uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
        mem_w32(va + 0, attrs);
        uint64_t ft = unix_to_filetime(st.st_mtime);
        mem_w64(va + 4, ft);
        mem_w64(va + 12, ft);
        mem_w64(va + 20, ft);
        mem_w32(va + 28, static_cast<uint32_t>(static_cast<uint64_t>(st.st_size) >> 32));
        mem_w32(va + 32, static_cast<uint32_t>(st.st_size));
    }
    write_guest_cstr(va + 44, 260, name);
}

void fill_find_data_w(uint32_t va, const std::string& dir, const std::string& name) {
    if (!va) return;
    std::memset(g_mem + va, 0, 592);
    struct stat st{};
    std::string full = dir + "/" + name;
    if (stat(full.c_str(), &st) == 0) {
        uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
        mem_w32(va + 0, attrs);
        uint64_t ft = unix_to_filetime(st.st_mtime);
        mem_w64(va + 4, ft);
        mem_w64(va + 12, ft);
        mem_w64(va + 20, ft);
        mem_w32(va + 28, static_cast<uint32_t>(static_cast<uint64_t>(st.st_size) >> 32));
        mem_w32(va + 32, static_cast<uint32_t>(st.st_size));
    }
    write_guest_wstr(va + 44, 260, name);
}

// Wait helper (caller must hold HandleTable::wait_mutex())
bool is_signaled_locked(const std::shared_ptr<WinHandle>& obj, uint32_t cur_tid) {
    if (!obj) return true;
    switch (obj->kind) {
        case HandleKind::Event:
        case HandleKind::Thread:
            return obj->signaled;
        case HandleKind::Semaphore:
            return obj->sem_count > 0;
        case HandleKind::Mutex:
            return obj->mutex_owner_tid == 0 || obj->mutex_owner_tid == cur_tid;
        default:
            return true;
    }
}

void acquire_signaled_locked(const std::shared_ptr<WinHandle>& obj, uint32_t cur_tid) {
    if (!obj) return;
    switch (obj->kind) {
        case HandleKind::Event:
            if (!obj->manual_reset) obj->signaled = false;
            break;
        case HandleKind::Semaphore:
            if (obj->sem_count > 0) obj->sem_count--;
            break;
        case HandleKind::Mutex:
            obj->mutex_owner_tid = cur_tid;
            obj->mutex_recursion++;
            break;
        default:
            break;
    }
}

uint32_t wait_single_object(const std::shared_ptr<WinHandle>& obj, uint32_t timeout_ms, uint32_t cur_tid) {
    if (!obj) return WAIT_OBJECT_0;
    std::unique_lock<std::mutex> lk(obj->mtx);
    if (is_signaled_locked(obj, cur_tid)) {
        acquire_signaled_locked(obj, cur_tid);
        return WAIT_OBJECT_0;
    }
    if (timeout_ms == 0) return WAIT_TIMEOUT;
    if (timeout_ms == INFINITE_TIMEOUT) {
        while (!is_signaled_locked(obj, cur_tid)) {
            obj->cv.wait(lk);
        }
        acquire_signaled_locked(obj, cur_tid);
        return WAIT_OBJECT_0;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!is_signaled_locked(obj, cur_tid)) {
        if (obj->cv.wait_until(lk, deadline) == std::cv_status::timeout) {
            if (is_signaled_locked(obj, cur_tid)) {
                acquire_signaled_locked(obj, cur_tid);
                return WAIT_OBJECT_0;
            }
            return WAIT_TIMEOUT;
        }
    }
    acquire_signaled_locked(obj, cur_tid);
    return WAIT_OBJECT_0;
}

uint32_t wait_objects(const std::vector<std::shared_ptr<WinHandle>>& objs, bool wait_all, uint32_t timeout_ms, uint32_t cur_tid) {
    if (objs.size() == 1) {
        return wait_single_object(objs[0], timeout_ms, cur_tid);
    }

    // Collect unique non-null handles sorted by pointer address for deadlock-free lock ordering
    std::vector<WinHandle*> uniq;
    uniq.reserve(objs.size());
    for (const auto& o : objs) {
        if (o) uniq.push_back(o.get());
    }
    std::sort(uniq.begin(), uniq.end());
    uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());

    auto& ht = HandleTable::instance();
    std::unique_lock<std::mutex> lk(ht.wait_mutex());

    for (WinHandle* h : uniq) h->multi_waiters.fetch_add(1, std::memory_order_seq_cst);
    struct MultiGuard {
        std::vector<WinHandle*>& v;
        ~MultiGuard() {
            for (WinHandle* h : v) h->multi_waiters.fetch_sub(1, std::memory_order_seq_cst);
        }
    } mg{uniq};

    auto check_and_acquire = [&]() -> int {
        for (WinHandle* h : uniq) h->mtx.lock();
        int res = -1;
        if (wait_all) {
            bool all_ok = true;
            for (const auto& o : objs) {
                if (!is_signaled_locked(o, cur_tid)) { all_ok = false; break; }
            }
            if (all_ok) {
                for (const auto& o : objs) acquire_signaled_locked(o, cur_tid);
                res = 0;
            }
        } else {
            for (size_t i = 0; i < objs.size(); ++i) {
                if (is_signaled_locked(objs[i], cur_tid)) {
                    acquire_signaled_locked(objs[i], cur_tid);
                    res = static_cast<int>(i);
                    break;
                }
            }
        }
        for (size_t i = uniq.size(); i > 0; --i) uniq[i - 1]->mtx.unlock();
        return res;
    };

    int idx = check_and_acquire();
    if (idx >= 0) return WAIT_OBJECT_0 + static_cast<uint32_t>(idx);
    if (timeout_ms == 0) return WAIT_TIMEOUT;

    if (timeout_ms == INFINITE_TIMEOUT) {
        while ((idx = check_and_acquire()) < 0) {
            ht.wait_cv().wait(lk);
        }
        return WAIT_OBJECT_0 + static_cast<uint32_t>(idx);
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while ((idx = check_and_acquire()) < 0) {
        if (ht.wait_cv().wait_until(lk, deadline) == std::cv_status::timeout) {
            idx = check_and_acquire();
            return (idx >= 0) ? (WAIT_OBJECT_0 + static_cast<uint32_t>(idx)) : WAIT_TIMEOUT;
        }
    }
    return WAIT_OBJECT_0 + static_cast<uint32_t>(idx);
}

// Guest thread trampoline
struct ThreadStartInfo {
    uint32_t start_va;
    uint32_t param;
    uint32_t stack_size;
    std::shared_ptr<WinHandle> handle;
};

thread_local std::shared_ptr<WinHandle> g_tls_thread_handle;
std::mutex g_tid_name_mtx;
std::unordered_map<uint32_t, uint64_t> g_guest_tid_to_mach;
std::unordered_map<uint32_t, std::string> g_guest_tid_names;

// Variant-independent PE addresses resolved once at startup from loaded .text byte signatures.
// If any signature fails to match uniquely, its address stays 0 (safely disabling that fast-path).
uint32_t g_va_threadstartex           = 0u;
uint32_t g_va_eathread_proc_1         = 0u;
uint32_t g_va_eathread_proc_2         = 0u;
uint32_t g_va_jobthread_wait_ret      = 0u;
uint32_t g_va_frame_limiter_qpc_ret   = 0u;
uint32_t g_va_autosave_tick_ret       = 0u;
uint32_t g_va_loadthread_tick_ret     = 0u;
uint32_t g_va_read_complete_sleep_ret = 0u;
uint32_t g_va_hdd_empty_sleep_ret     = 0u;
uint32_t g_va_hdd_shutdown_sleep_ret  = 0u;

void resolve_kernel32_pe_hooks() {
    const auto& mem = GuestMemory::instance();
    g_va_threadstartex = mem.find_text_pattern_unique(
        "56 E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? 50 E8 ?? ?? ?? ?? 85 C0 75 2B "
        "8B 74 24 08 56 E8 ?? ?? ?? ?? 50 E8 ?? ?? ?? ?? 85 C0 75 0D");
    auto ea_procs = mem.find_text_pattern_all(
        "55 8B EC 6A FF 68 ?? ?? ?? ?? 68 ?? ?? ?? ?? 64 A1 00 00 00 00 50 "
        "64 89 25 00 00 00 00 83 EC 28 53 56 57 89 65 E8 8B 75 08 8B 5E 10 89 5D DC");
    if (ea_procs.size() == 2u) {
        g_va_eathread_proc_1 = ea_procs[0];
        g_va_eathread_proc_2 = ea_procs[1];
    }
    g_va_jobthread_wait_ret = mem.find_text_pattern_unique(
        "8B 4E 04 8B 11 8B 42 54 FF D0 8B 4E 28 50 51 FF D7 80 7E 09 00 74 D7 5F 33 C0 5E C2 04 00", 17);
    g_va_frame_limiter_qpc_ret = mem.find_text_pattern_unique(
        "2B 46 08 1B 4E 0C 3B 4E 2C 7F 32 7C 05 3B 46 28 73 2B "
        "8D 4C 24 10 51 FF D3 8B 44 24 10 8B 4C 24 14 8B F8 2B 46 08", 25);
    g_va_autosave_tick_ret = mem.find_text_pattern_unique(
        "FF 15 ?? ?? ?? ?? 2B 44 24 10 3D E8 03 00 00 72 EF 5F 5E 5D 33 C0 5B 81 C4 0C 01 00 00 C2 0C 00", 6);
    g_va_loadthread_tick_ret = mem.find_text_pattern_unique(
        "FF D5 2B 44 24 10 3D E8 03 00 00 72 F3 5F 5E 5D 33 C0 5B 81 C4 0C 01 00 00 C2 04 00", 2);
    g_va_read_complete_sleep_ret = mem.find_text_pattern_unique(
        "69 C0 E8 03 00 00 C1 EA 0A 33 D2 F7 F7 3B C8 73 0B 6A 01 2B C1 50 "
        "FF 15 ?? ?? ?? ?? 56 FF 15 ?? ?? ?? ?? 8B 44 24 10 83 C0 03 83 F8 03", 28);
    g_va_hdd_empty_sleep_ret = mem.find_text_pattern_unique(
        "FF 94 24 74 01 00 00 83 C4 18 E9 ?? ?? ?? ?? 6A 01 6A 0F "
        "FF 15 ?? ?? ?? ?? E9 ?? ?? ?? ?? 8B 35 ?? ?? ?? ?? 81 C6 48 7A 02 00", 25);
    g_va_hdd_shutdown_sleep_ret = mem.find_text_pattern_unique(
        "8B 7C 24 18 6A 01 6A 0F FF 15 ?? ?? ?? ?? 57 C6 44 24 17 01 "
        "FF 15 ?? ?? ?? ?? 8B 74 24 14 33 FF", 14);
}

void* guest_thread_trampoline(void* raw) {
    uint32_t start_va = 0, param = 0, stack_size = 0;
    std::shared_ptr<WinHandle> h;
    {
        std::unique_ptr<ThreadStartInfo> info(static_cast<ThreadStartInfo*>(raw));
        start_va = info->start_va;
        param = info->param;
        stack_size = info->stack_size;
        h = std::move(info->handle);
    } // Destroy ThreadStartInfo BEFORE call_va so ExitThread/pthread_exit never leaks it!

    g_tls_thread_handle = h;
    uint64_t my_mach_tid = 0;
    pthread_threadid_np(nullptr, &my_mach_tid);

    auto apply_thread_label = [&](uint32_t sva, uint32_t prm) {
        std::string lbl;
        {
            std::lock_guard<std::mutex> lk(g_tid_name_mtx);
            g_guest_tid_to_mach[h->tid] = my_mach_tid;
            auto it = g_guest_tid_names.find(h->tid);
            if (it != g_guest_tid_names.end() && !it->second.empty()) lbl = it->second;
        }
        if (lbl.empty()) {
            uint32_t real_va = sva;
            if (g_va_threadstartex != 0u && sva == g_va_threadstartex && prm >= 0x10000u && prm < 0xF0000000u) {
                uint32_t inner_va = mem_r32(prm + 0x54u);
                uint32_t inner_param = mem_r32(prm + 0x58u);
                if (inner_va) real_va = inner_va;
                if (((g_va_eathread_proc_1 != 0u && inner_va == g_va_eathread_proc_1) ||
                     (g_va_eathread_proc_2 != 0u && inner_va == g_va_eathread_proc_2)) &&
                    inner_param >= 0x10000u && inner_param < 0xF0000000u) {
                    uint32_t ea_va = mem_r32(inner_param + 0x10u);
                    if (ea_va) real_va = ea_va;
                }
            }
            char tname[32];
            std::snprintf(tname, sizeof(tname), "BP_0x%08X", real_va);
            lbl = tname;
        }
        pthread_setname_np(lbl.c_str());
        if (my_mach_tid) register_thread_label_for_tid(my_mach_tid, lbl);
    };
    apply_thread_label(start_va, param);

    // Wait if created suspended
    int32_t initial_prio = 0;
    {
        std::unique_lock<std::mutex> lk(h->mtx);
        while (h->suspended) h->cv.wait(lk);
        initial_prio = h->priority;
    }
    // Apply any Win32 thread priority configured before ResumeThread (e.g., RWAudioCore Dac)
    if (initial_prio != 0) {
        qos_class_t qc = QOS_CLASS_USER_INITIATED;
        int rel = 0;
        integer_t imp = 0;
        if (initial_prio >= 15)      { qc = QOS_CLASS_USER_INTERACTIVE; rel = 0;  imp = 15; }
        else if (initial_prio >= 2)  { qc = QOS_CLASS_USER_INTERACTIVE; rel = -1; imp = 8;  }
        else if (initial_prio >= 1)  { qc = QOS_CLASS_USER_INTERACTIVE; rel = -2; imp = 4;  }
        else if (initial_prio <= -15){ qc = QOS_CLASS_BACKGROUND;       rel = 0;  imp = -15;}
        else if (initial_prio <= -2) { qc = QOS_CLASS_UTILITY;          rel = -2; imp = -8; }
        else if (initial_prio < 0)   { qc = QOS_CLASS_UTILITY;          rel = 0;  imp = -4; }
        pthread_set_qos_class_self_np(qc, rel);
        thread_precedence_policy_data_t pol{imp};
        thread_policy_set(mach_thread_self(), THREAD_PRECEDENCE_POLICY,
                          reinterpret_cast<thread_policy_t>(&pol), THREAD_PRECEDENCE_POLICY_COUNT);
    }
    // Re-apply label in case RaiseException(0x406D1388) named this thread while suspended
    apply_thread_label(start_va, param);

    X86Context ctx{};
    ctx.fpu_cw = 0x037Fu;
    ctx.mxcsr = 0x1F80u;
    ctx.thread_id = h->tid;
    uint32_t teb_va = 0;
    ctx.esp = GuestMemory::instance().alloc_thread_stack_and_teb(h->tid, teb_va, stack_size);
    ctx.fs_base = teb_va;
    g_crash_ctx = &ctx;

    // stdcall thread proc: DWORD WINAPI ThreadProc(LPVOID lpParam)
    push32(&ctx, param);
    push32(&ctx, 0x00000000u); // Sentinel return VA
    Dispatch::instance().call_va(&ctx, start_va);
    g_crash_ctx = nullptr;
    GuestMemory::instance().free_thread_stack_and_teb(teb_va);

    {
        std::lock_guard<std::mutex> lk(g_tid_name_mtx);
        g_guest_tid_to_mach.erase(h->tid);
        g_guest_tid_names.erase(h->tid);
    }
    {
        std::lock_guard<std::mutex> lk(h->mtx);
        h->exit_code = ctx.eax;
        h->signaled = true;
        h->cv.notify_all();
    }
    notify_handle_multi_waiters(*h);
    g_tls_thread_handle.reset();
    return nullptr;
}

uint32_t do_create_file(X86Context* ctx, const std::string& win_path, uint32_t access, uint32_t disp) {
    bool r = (access & (0x80000000u | 0x10000000u | 0x02000000u | 0x00000001u)) != 0;
    bool w = (access & (0x40000000u | 0x10000000u | 0x02000000u | 0x00000002u | 0x00000004u)) != 0;
    bool want_write = w || disp == 1 || disp == 2 || disp == 4 || disp == 5;
    std::string host = VFS::instance().resolve_path(win_path, want_write);

    int flags = 0;
    if (r && w) flags = O_RDWR;
    else if (w || disp == 1 || disp == 2 || disp == 5) flags = r ? O_RDWR : O_WRONLY;
    else flags = O_RDONLY;

    bool existed_before = (disp == 2 || disp == 4) && (::access(host.c_str(), F_OK) == 0);
    switch (disp) {
        case 1: flags |= O_CREAT | O_EXCL; break;  // CREATE_NEW
        case 2: flags |= O_CREAT | O_TRUNC; break; // CREATE_ALWAYS
        case 3: break;                             // OPEN_EXISTING
        case 4: flags |= O_CREAT; break;           // OPEN_ALWAYS
        case 5: flags |= O_TRUNC; break;           // TRUNCATE_EXISTING
    }

    if (want_write) {
        std::error_code ec;
        fs::create_directories(fs::path(host).parent_path(), ec);
    }

    int fd = ::open(host.c_str(), flags, 0644);
    if (fd < 0) {
        static const bool trace_vfs = (std::getenv("BP_TRACE_VFS") != nullptr);
        if (trace_vfs && win_path.find("BurnoutParadise.exe") == std::string::npos) {
            std::fprintf(stderr, "[VFS MISS] CreateFile('%s' -> '%s') errno=%d\n", win_path.c_str(), host.c_str(), errno);
        }
        uint32_t err = 5u;
        if (errno == ENOENT) err = 2u;
        else if (errno == EEXIST) err = 80u; // ERROR_FILE_EXISTS
        set_last_error(ctx, err);
        return INVALID_HANDLE_VAL;
    }
    auto h = std::make_shared<WinHandle>();
    h->kind = HandleKind::File;
    h->fd = fd;
    h->path = host;
    set_last_error(ctx, existed_before ? 183u : 0u); // ERROR_ALREADY_EXISTS on CREATE_ALWAYS/OPEN_ALWAYS
    return HandleTable::instance().alloc(h);
}

}  // namespace

uint32_t wait_win32_objects(const std::vector<std::shared_ptr<WinHandle>>& objs, bool wait_all, uint32_t timeout_ms, uint32_t cur_tid) {
    return wait_objects(objs, wait_all, timeout_ms, cur_tid);
}

bool HandleTable::close(uint32_t h) {
    std::shared_ptr<WinHandle> obj;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = handles_.find(h);
        if (it == handles_.end()) return false;
        obj = std::move(it->second);
        handles_.erase(it);
    }
    // ~WinHandle() closes fd safely once the last shared_ptr reference drops (zero fd leaks!)
    return true;
}

void register_kernel32() {
    resolve_kernel32_pe_hooks();
    auto& d = Dispatch::instance();
    auto reg = [&](const char* name, auto&& h) {
        d.register_import("KERNEL32.dll", name, std::forward<decltype(h)>(h));
    };

    // ---- Memory ----
    reg("GetProcessHeap", [](X86Context* c) { ret_stdcall(c, 0, 0x00010000u); });
    reg("HeapCreate", [](X86Context* c) { ret_stdcall(c, 3, 0x00010000u); });
    reg("HeapDestroy", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    reg("HeapAlloc", [](X86Context* c) {
        uint32_t flags = stack_arg(c, 1), sz = stack_arg(c, 2);
        ret_stdcall(c, 3, GuestMemory::instance().heap_alloc(sz, (flags & 8u) != 0));
    });
    reg("HeapReAlloc", [](X86Context* c) {
        uint32_t flags = stack_arg(c, 1), ptr = stack_arg(c, 2), sz = stack_arg(c, 3);
        ret_stdcall(c, 4, GuestMemory::instance().heap_realloc(ptr, sz, (flags & 8u) != 0));
    });
    reg("HeapFree", [](X86Context* c) {
        uint32_t ptr = stack_arg(c, 2);
        ret_stdcall(c, 3, GuestMemory::instance().heap_free(ptr) ? 1u : 0u);
    });
    reg("HeapSize", [](X86Context* c) {
        uint32_t ptr = stack_arg(c, 2);
        ret_stdcall(c, 3, GuestMemory::instance().heap_size(ptr));
    });
    reg("VirtualAlloc", [](X86Context* c) {
        uint32_t addr = stack_arg(c, 0), sz = stack_arg(c, 1), at = stack_arg(c, 2), prot = stack_arg(c, 3);
        ret_stdcall(c, 4, GuestMemory::instance().virtual_alloc(addr, sz, at, prot));
    });
    reg("VirtualFree", [](X86Context* c) {
        uint32_t addr = stack_arg(c, 0), sz = stack_arg(c, 1), ft = stack_arg(c, 2);
        ret_stdcall(c, 3, GuestMemory::instance().virtual_free(addr, sz, ft) ? 1u : 0u);
    });
    reg("VirtualProtect", [](X86Context* c) {
        uint32_t addr = stack_arg(c, 0), sz = stack_arg(c, 1), newp = stack_arg(c, 2), oldp = stack_arg(c, 3);
        if ((newp & 0xF0u) != 0 && addr && sz >= 16u) {
            // PAGE_EXECUTE* -> check for statically recompiled AEMS audio DSP module
            const char* name = nullptr;
            if (BpFunc fn = bp_lookup_aems_func(g_mem + addr, sz, &name)) {
                Dispatch::instance().register_dynamic_func(addr, fn);
            }
        }
        if (oldp) mem_w32(oldp, 0x04u); // PAGE_READWRITE
        ret_stdcall(c, 4, 1);
    });
    reg("VirtualQuery", [](X86Context* c) {
        uint32_t addr = stack_arg(c, 0), buf = stack_arg(c, 1), len = stack_arg(c, 2);
        if (buf && len >= 28) {
            uint32_t base = 0, sz = 0;
            uint32_t state = GuestMemory::instance().virtual_query(addr, base, sz);
            mem_w32(buf + 0, base);
            mem_w32(buf + 4, base);
            mem_w32(buf + 8, 0x04u);
            mem_w32(buf + 12, sz);
            mem_w32(buf + 16, state);
            mem_w32(buf + 20, 0x04u);
            mem_w32(buf + 24, 0x20000u); // MEM_PRIVATE
            ret_stdcall(c, 3, 28);
            return;
        }
        ret_stdcall(c, 3, 0);
    });
    reg("GlobalAlloc", [](X86Context* c) {
        uint32_t flags = stack_arg(c, 0), sz = stack_arg(c, 1);
        ret_stdcall(c, 2, GuestMemory::instance().heap_alloc(sz, (flags & 0x40u) != 0));
    });
    reg("GlobalFree", [](X86Context* c) {
        GuestMemory::instance().heap_free(stack_arg(c, 0));
        ret_stdcall(c, 1, 0);
    });
    reg("GlobalLock", [](X86Context* c) { ret_stdcall(c, 1, stack_arg(c, 0)); });
    reg("GlobalUnlock", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    reg("LocalFree", [](X86Context* c) {
        GuestMemory::instance().heap_free(stack_arg(c, 0));
        ret_stdcall(c, 1, 0);
    });
    reg("FlushInstructionCache", [](X86Context* c) { ret_stdcall(c, 3, 1); });

    // ---- Critical Sections ----
    reg("InitializeCriticalSection", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        (void)get_or_create_cs(va);
        ret_stdcall(c, 1, 0);
    });
    reg("InitializeCriticalSectionAndSpinCount", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        (void)get_or_create_cs(va);
        ret_stdcall(c, 2, 1);
    });
    reg("EncodePointer", [](X86Context* c) { ret_stdcall(c, 1, stack_arg(c, 0) ^ 0xA55AA55Au); });
    reg("DecodePointer", [](X86Context* c) { ret_stdcall(c, 1, stack_arg(c, 0) ^ 0xA55AA55Au); });
    reg("FlsAlloc", [](X86Context* c) {
        ret_stdcall(c, 1, alloc_tls_slot());
    });
    reg("FlsFree", [](X86Context* c) {
        free_tls_slot(stack_arg(c, 0));
        ret_stdcall(c, 1, 1);
    });
    reg("FlsGetValue", [](X86Context* c) {
        set_last_error(c, 0);
        ret_stdcall(c, 1, tls_get(stack_arg(c, 0)));
    });
    reg("FlsSetValue", [](X86Context* c) {
        tls_set(stack_arg(c, 0), stack_arg(c, 1));
        ret_stdcall(c, 2, 1);
    });
    reg("DeleteCriticalSection", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        auto& sh = g_cs_shards[cs_shard_idx(va)];
        std::lock_guard<std::mutex> lk(sh.mtx);
        sh.map.erase(va);
        ret_stdcall(c, 1, 0);
    });
    reg("EnterCriticalSection", [](X86Context* c) {
        auto cs = get_or_create_cs(stack_arg(c, 0));
        cs->lock();
        ret_stdcall(c, 1, 0);
    });
    reg("TryEnterCriticalSection", [](X86Context* c) {
        auto cs = get_or_create_cs(stack_arg(c, 0));
        bool ok = cs->try_lock();
        ret_stdcall(c, 1, ok ? 1u : 0u);
    });
    reg("LeaveCriticalSection", [](X86Context* c) {
        if (auto cs = find_cs(stack_arg(c, 0))) {
            cs->unlock();
        }
        ret_stdcall(c, 1, 0);
    });

    // ---- Interlocked (alignment-safe for Apple Silicon ARM64 LSE) ----
    reg("InterlockedIncrement", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        uint32_t r = 0;
        if (va) {
            if (__builtin_expect((va & 3u) == 0, 1)) {
                r = __atomic_add_fetch((uint32_t*)(g_mem + va), 1u, __ATOMIC_SEQ_CST);
            } else {
                bp_spin_lock();
                r = mem_r32(va) + 1u;
                mem_w32(va, r);
                bp_spin_unlock();
            }
        }
        ret_stdcall(c, 1, r);
    });
    reg("InterlockedDecrement", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        uint32_t r = 0;
        if (va) {
            if (__builtin_expect((va & 3u) == 0, 1)) {
                r = __atomic_sub_fetch((uint32_t*)(g_mem + va), 1u, __ATOMIC_SEQ_CST);
            } else {
                bp_spin_lock();
                r = mem_r32(va) - 1u;
                mem_w32(va, r);
                bp_spin_unlock();
            }
        }
        ret_stdcall(c, 1, r);
    });
    reg("InterlockedExchange", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0), val = stack_arg(c, 1);
        uint32_t old = 0;
        if (va) {
            if (__builtin_expect((va & 3u) == 0, 1)) {
                old = __atomic_exchange_n((uint32_t*)(g_mem + va), val, __ATOMIC_SEQ_CST);
            } else {
                bp_spin_lock();
                old = mem_r32(va);
                mem_w32(va, val);
                bp_spin_unlock();
            }
        }
        ret_stdcall(c, 2, old);
    });
    reg("InterlockedExchangeAdd", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0), val = stack_arg(c, 1);
        uint32_t old = 0;
        if (va) {
            if (__builtin_expect((va & 3u) == 0, 1)) {
                old = __atomic_fetch_add((uint32_t*)(g_mem + va), val, __ATOMIC_SEQ_CST);
            } else {
                bp_spin_lock();
                old = mem_r32(va);
                mem_w32(va, old + val);
                bp_spin_unlock();
            }
        }
        ret_stdcall(c, 2, old);
    });
    reg("InterlockedCompareExchange", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0), exch = stack_arg(c, 1), comp = stack_arg(c, 2);
        if (va) {
            if (__builtin_expect((va & 3u) == 0, 1)) {
                __atomic_compare_exchange_n((uint32_t*)(g_mem + va), &comp, exch, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            } else {
                bp_spin_lock();
                uint32_t cur = mem_r32(va);
                if (cur == comp) mem_w32(va, exch);
                comp = cur;
                bp_spin_unlock();
            }
        }
        ret_stdcall(c, 3, comp);
    });

    // ---- Events, Mutexes, Semaphores, Threads, Waits ----
    reg("CreateEventA", [](X86Context* c) {
        bool manual = stack_arg(c, 1) != 0;
        bool init = stack_arg(c, 2) != 0;
        std::string nm = read_guest_cstr(stack_arg(c, 3));
        bool existed = false;
        uint32_t hid = HandleTable::instance().find_or_create_named(HandleKind::Event, nm, [&]() {
            auto h = std::make_shared<WinHandle>();
            h->kind = HandleKind::Event;
            h->manual_reset = manual;
            h->signaled = init;
            h->name = nm;
            return h;
        }, existed);
        set_last_error(c, existed ? 183u : 0u);
        ret_stdcall(c, 4, hid);
    });
    reg("OpenEventA", [](X86Context* c) {
        std::string nm = read_guest_cstr(stack_arg(c, 2));
        auto ex = HandleTable::instance().find_named(HandleKind::Event, nm);
        if (!ex) { set_last_error(c, 2u); ret_stdcall(c, 3, 0); return; }
        ret_stdcall(c, 3, HandleTable::instance().alloc(ex));
    });
    reg("SetEvent", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        if (h) {
            {
                std::lock_guard<std::mutex> lk(h->mtx);
                h->signaled = true;
                if (h->manual_reset) h->cv.notify_all();
                else h->cv.notify_one();
            }
            notify_handle_multi_waiters(*h);
        }
        ret_stdcall(c, 1, h ? 1u : 0u);
    });
    reg("ResetEvent", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        if (h) {
            std::lock_guard<std::mutex> lk(h->mtx);
            h->signaled = false;
        }
        ret_stdcall(c, 1, h ? 1u : 0u);
    });
    reg("CreateMutexA", [](X86Context* c) {
        bool init_owner = stack_arg(c, 1) != 0;
        std::string nm = read_guest_cstr(stack_arg(c, 2));
        bool existed = false;
        uint32_t hid = HandleTable::instance().find_or_create_named(HandleKind::Mutex, nm, [&]() {
            auto h = std::make_shared<WinHandle>();
            h->kind = HandleKind::Mutex;
            h->name = nm;
            if (init_owner) { h->mutex_owner_tid = c->thread_id; h->mutex_recursion = 1; }
            return h;
        }, existed);
        set_last_error(c, existed ? 183u : 0u);
        ret_stdcall(c, 3, hid);
    });
    reg("OpenMutexA", [](X86Context* c) {
        std::string nm = read_guest_cstr(stack_arg(c, 2));
        auto ex = HandleTable::instance().find_named(HandleKind::Mutex, nm);
        if (!ex) { set_last_error(c, 2u); ret_stdcall(c, 3, 0); return; }
        ret_stdcall(c, 3, HandleTable::instance().alloc(ex));
    });
    reg("ReleaseMutex", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        if (h && h->kind == HandleKind::Mutex) {
            bool released = false;
            bool ok = false;
            {
                std::lock_guard<std::mutex> lk(h->mtx);
                if (h->mutex_owner_tid == c->thread_id && h->mutex_recursion > 0) {
                    ok = true;
                    --h->mutex_recursion;
                    if (h->mutex_recursion == 0) {
                        h->mutex_owner_tid = 0;
                        h->cv.notify_one();
                        released = true;
                    }
                }
            }
            if (released) notify_handle_multi_waiters(*h);
            if (!ok) set_last_error(c, 288u); // ERROR_NOT_OWNER
            ret_stdcall(c, 1, ok ? 1u : 0u);
            return;
        }
        set_last_error(c, 6u);
        ret_stdcall(c, 1, 0);
    });
    reg("CreateSemaphoreA", [](X86Context* c) {
        int32_t init = static_cast<int32_t>(stack_arg(c, 1));
        int32_t maxc = static_cast<int32_t>(stack_arg(c, 2));
        std::string nm = read_guest_cstr(stack_arg(c, 3));
        bool existed = false;
        uint32_t hid = HandleTable::instance().find_or_create_named(HandleKind::Semaphore, nm, [&]() {
            auto h = std::make_shared<WinHandle>();
            h->kind = HandleKind::Semaphore;
            h->sem_count = init;
            h->sem_max = maxc;
            h->name = nm;
            return h;
        }, existed);
        set_last_error(c, existed ? 183u : 0u);
        ret_stdcall(c, 4, hid);
    });
    reg("ReleaseSemaphore", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        int32_t rel = static_cast<int32_t>(stack_arg(c, 1));
        uint32_t prev_va = stack_arg(c, 2);
        if (h && h->kind == HandleKind::Semaphore && rel > 0) {
            bool ok = false;
            {
                std::lock_guard<std::mutex> lk(h->mtx);
                if (prev_va) mem_w32(prev_va, static_cast<uint32_t>(h->sem_count));
                if (h->sem_count <= h->sem_max - rel) {
                    h->sem_count += rel;
                    if (rel == 1) h->cv.notify_one();
                    else h->cv.notify_all();
                    ok = true;
                }
            }
            if (ok) {
                notify_handle_multi_waiters(*h);
                ret_stdcall(c, 3, 1);
                return;
            }
            set_last_error(c, 298u); // ERROR_TOO_MANY_POSTS
            ret_stdcall(c, 3, 0);
            return;
        }
        set_last_error(c, (rel <= 0) ? 87u : 6u);
        ret_stdcall(c, 3, 0);
    });
    reg("WaitForSingleObject", [](X86Context* c) {
        uint32_t hv = stack_arg(c, 0);
        auto h = HandleTable::instance().get(hv);
        uint32_t ms = stack_arg(c, 1);
        if (!h) {
            set_last_error(c, 6u); // ERROR_INVALID_HANDLE
            ret_stdcall(c, 2, WAIT_FAILED);
            return;
        }
        // Criterion's JobThread::Run() polls with a 1ms fallback timeout even though
        // JobManager::WakeAllActiveThreads() already signals SetEvent() on job submit.
        // Raising the idle safety-net timeout from 1ms -> 10ms eliminates ~6,000 idle wakeups/sec with 0us job latency!
        if (ms == 1u && g_va_jobthread_wait_ret != 0u && mem_r32(c->esp) == g_va_jobthread_wait_ret) {
            ms = 10u;
        }
        ret_stdcall(c, 2, wait_single_object(h, ms, c->thread_id));
    });
    reg("WaitForMultipleObjects", [](X86Context* c) {
        uint32_t cnt = stack_arg(c, 0), arr_va = stack_arg(c, 1);
        bool wait_all = stack_arg(c, 2) != 0;
        uint32_t ms = stack_arg(c, 3);
        if (cnt == 0 || cnt > 64 || !arr_va) {
            set_last_error(c, 87u);
            ret_stdcall(c, 4, WAIT_FAILED);
            return;
        }
        std::vector<std::shared_ptr<WinHandle>> objs;
        objs.reserve(cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            auto obj = HandleTable::instance().get(mem_r32(arr_va + i * 4u));
            if (!obj) {
                set_last_error(c, 6u);
                ret_stdcall(c, 4, WAIT_FAILED);
                return;
            }
            objs.push_back(std::move(obj));
        }
        ret_stdcall(c, 4, wait_objects(objs, wait_all, ms, c->thread_id));
    });
    reg("CreateThread", [](X86Context* c) {
        uint32_t stack_sz = stack_arg(c, 1);
        uint32_t start_va = stack_arg(c, 2);
        uint32_t param = stack_arg(c, 3);
        uint32_t flags = stack_arg(c, 4);
        uint32_t tid_va = stack_arg(c, 5);
        auto h = std::make_shared<WinHandle>();
        h->kind = HandleKind::Thread;
        h->tid = g_next_tid.fetch_add(1);
        h->suspended = (flags & 4u) != 0; // CREATE_SUSPENDED

        auto* info = new ThreadStartInfo{start_va, param, stack_sz, h};
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        int rc = pthread_create(&h->pth, &attr, guest_thread_trampoline, info);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            delete info;
            set_last_error(c, 8u); // ERROR_NOT_ENOUGH_MEMORY
            ret_stdcall(c, 6, 0);
            return;
        }
        h->has_pthread = true;
        if (tid_va) mem_w32(tid_va, h->tid);
        ret_stdcall(c, 6, HandleTable::instance().alloc(h));
    });
    reg("ResumeThread", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        if (h && h->kind == HandleKind::Thread) {
            std::lock_guard<std::mutex> lk(h->mtx);
            uint32_t prev = h->suspended ? 1u : 0u;
            h->suspended = false;
            h->cv.notify_all();
            ret_stdcall(c, 1, prev);
            return;
        }
        ret_stdcall(c, 1, 0);
    });
    reg("ExitThread", [](X86Context* c) {
        uint32_t code = stack_arg(c, 0);
        uint32_t fs_base = c->fs_base;
        g_crash_ctx = nullptr;
        if (g_tls_thread_handle) {
            auto h = std::move(g_tls_thread_handle);
            {
                std::lock_guard<std::mutex> lk(g_tid_name_mtx);
                g_guest_tid_to_mach.erase(h->tid);
                g_guest_tid_names.erase(h->tid);
            }
            {
                std::lock_guard<std::mutex> lk(h->mtx);
                h->exit_code = code;
                h->signaled = true;
                h->cv.notify_all();
            }
            notify_handle_multi_waiters(*h);
        }
        // MSVC CRT _endthreadex exits via ExitThread, bypassing guest_thread_trampoline cleanup;
        // release the 4 MiB guest stack and TEB slot so short-lived worker threads don't leak.
        if (fs_base > 0x01800000u) {
            GuestMemory::instance().free_thread_stack_and_teb(fs_base);
        }
        pthread_exit(reinterpret_cast<void*>(static_cast<uintptr_t>(code)));
    });
    reg("GetExitCodeThread", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        uint32_t out_va = stack_arg(c, 1);
        if (h && out_va) {
            uint32_t code = 0;
            {
                std::lock_guard<std::mutex> lk(h->mtx);
                code = h->exit_code;
            }
            mem_w32(out_va, code);
            ret_stdcall(c, 2, 1);
            return;
        }
        ret_stdcall(c, 2, 0);
    });
    reg("SetThreadPriority", [](X86Context* c) {
        uint32_t hv = stack_arg(c, 0);
        int32_t prio = static_cast<int32_t>(stack_arg(c, 1));
        auto apply_prio = [](int32_t p, thread_port_t mach_th, bool is_self) {
            qos_class_t qc = QOS_CLASS_USER_INITIATED;
            int rel = 0;
            integer_t imp = 0;
            if (p >= 15)       { qc = QOS_CLASS_USER_INTERACTIVE; rel = 0;  imp = 15; }
            else if (p >= 2)   { qc = QOS_CLASS_USER_INTERACTIVE; rel = -1; imp = 8;  }
            else if (p >= 1)   { qc = QOS_CLASS_USER_INTERACTIVE; rel = -2; imp = 4;  }
            else if (p <= -15) { qc = QOS_CLASS_BACKGROUND;       rel = 0;  imp = -15;}
            else if (p <= -2)  { qc = QOS_CLASS_UTILITY;          rel = -2; imp = -8; }
            else if (p < 0)    { qc = QOS_CLASS_UTILITY;          rel = 0;  imp = -4; }
            if (is_self) pthread_set_qos_class_self_np(qc, rel);
            if (mach_th != MACH_PORT_NULL) {
                thread_precedence_policy_data_t pol{imp};
                thread_policy_set(mach_th, THREAD_PRECEDENCE_POLICY,
                                  reinterpret_cast<thread_policy_t>(&pol), THREAD_PRECEDENCE_POLICY_COUNT);
            }
        };
        if (hv == 0xFFFFFFFEu) {
            if (g_tls_thread_handle) {
                std::lock_guard<std::mutex> lk(g_tls_thread_handle->mtx);
                g_tls_thread_handle->priority = prio;
            }
            apply_prio(prio, mach_thread_self(), true);
            ret_stdcall(c, 2, 1);
            return;
        }
        auto h = HandleTable::instance().get(hv);
        if (h && h->kind == HandleKind::Thread) {
            bool is_self = (h->tid == c->thread_id);
            thread_port_t mach_th = MACH_PORT_NULL;
            {
                std::lock_guard<std::mutex> lk(h->mtx);
                h->priority = prio;
                if (is_self) mach_th = mach_thread_self();
                else if (h->has_pthread && !h->signaled) mach_th = pthread_mach_thread_np(h->pth);
            }
            apply_prio(prio, mach_th, is_self);
            ret_stdcall(c, 2, 1);
            return;
        }
        ret_stdcall(c, 2, 1);
    });
    reg("GetThreadPriority", [](X86Context* c) {
        uint32_t hv = stack_arg(c, 0);
        if (hv == 0xFFFFFFFEu) {
            int32_t p = 0;
            if (g_tls_thread_handle) {
                std::lock_guard<std::mutex> lk(g_tls_thread_handle->mtx);
                p = g_tls_thread_handle->priority;
            }
            ret_stdcall(c, 1, static_cast<uint32_t>(p));
            return;
        }
        auto h = HandleTable::instance().get(hv);
        if (h && h->kind == HandleKind::Thread) {
            std::lock_guard<std::mutex> lk(h->mtx);
            ret_stdcall(c, 1, static_cast<uint32_t>(h->priority));
            return;
        }
        ret_stdcall(c, 1, 0);
    });
    reg("SetThreadIdealProcessor", [](X86Context* c) { ret_stdcall(c, 2, 0); });
    reg("GetCurrentThread", [](X86Context* c) { ret_stdcall(c, 0, 0xFFFFFFFEu); });
    reg("GetCurrentThreadId", [](X86Context* c) { ret_stdcall(c, 0, c->thread_id); });
    reg("GetCurrentProcess", [](X86Context* c) { ret_stdcall(c, 0, 0xFFFFFFFFu); });
    reg("GetCurrentProcessId", [](X86Context* c) { ret_stdcall(c, 0, 1000u); });
    reg("CloseHandle", [](X86Context* c) {
        ret_stdcall(c, 1, HandleTable::instance().close(stack_arg(c, 0)) ? 1u : 1u);
    });
    reg("DuplicateHandle", [](X86Context* c) {
        uint32_t src = stack_arg(c, 1), out_va = stack_arg(c, 3);
        uint32_t dup = 0;
        if (src == 0xFFFFFFFEu) {
            // Convert GetCurrentThread() pseudo-handle into a real waitable thread handle
            // (critical for EAThread worker join on online-cancel / shutdown!).
            if (!g_tls_thread_handle) {
                auto mh = std::make_shared<WinHandle>();
                mh->kind = HandleKind::Thread;
                mh->tid = c->thread_id;
                g_tls_thread_handle = mh;
            }
            dup = HandleTable::instance().alloc(g_tls_thread_handle);
        } else {
            dup = HandleTable::instance().duplicate(src);
        }
        if (out_va) mem_w32(out_va, dup ? dup : src);
        ret_stdcall(c, 7, (dup || src == 0xFFFFFFFFu) ? 1u : 0u);
    });

    // ---- TLS ----
    reg("TlsAlloc", [](X86Context* c) {
        ret_stdcall(c, 0, alloc_tls_slot());
    });
    reg("TlsFree", [](X86Context* c) {
        free_tls_slot(stack_arg(c, 0));
        ret_stdcall(c, 1, 1);
    });
    reg("TlsGetValue", [](X86Context* c) {
        set_last_error(c, 0);
        ret_stdcall(c, 1, tls_get(stack_arg(c, 0)));
    });
    reg("TlsSetValue", [](X86Context* c) {
        tls_set(stack_arg(c, 0), stack_arg(c, 1));
        ret_stdcall(c, 2, 1);
    });

    // ---- Files & Directories ----
    reg("CreateFileA", [](X86Context* c) {
        std::string p = read_guest_cstr(stack_arg(c, 0));
        uint32_t acc = stack_arg(c, 1), disp = stack_arg(c, 4);
        ret_stdcall(c, 7, do_create_file(c, p, acc, disp));
    });
    reg("CreateFileW", [](X86Context* c) {
        std::string p = read_guest_wstr_utf8(stack_arg(c, 0));
        uint32_t acc = stack_arg(c, 1), disp = stack_arg(c, 4);
        ret_stdcall(c, 7, do_create_file(c, p, acc, disp));
    });
    reg("ReadFile", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        uint32_t buf = stack_arg(c, 1), nbytes = stack_arg(c, 2), read_va = stack_arg(c, 3), ovl = stack_arg(c, 4);
        if (!h || h->fd < 0) { set_last_error(c, 6u); ret_stdcall(c, 5, 0); return; }
        ssize_t got = 0;
        if (ovl) {
            off_t off = static_cast<off_t>(mem_r32(ovl + 8)) | (static_cast<off_t>(mem_r32(ovl + 12)) << 32);
            got = read_all_eintr(h->fd, g_mem + buf, nbytes, true, off);
        } else {
            got = read_all_eintr(h->fd, g_mem + buf, nbytes, false, 0);
        }
        if (got < 0) { set_last_error(c, 5u); ret_stdcall(c, 5, 0); return; }
        if (read_va) mem_w32(read_va, static_cast<uint32_t>(got));
        if (ovl) {
            mem_w32(ovl + 0, 0u);
            mem_w32(ovl + 4, static_cast<uint32_t>(got));
            uint32_t hev = mem_r32(ovl + 16);
            if (auto eh = HandleTable::instance().get(hev)) {
                {
                    std::lock_guard<std::mutex> lk(eh->mtx);
                    eh->signaled = true;
                    if (eh->manual_reset) eh->cv.notify_all();
                    else eh->cv.notify_one();
                }
                notify_handle_multi_waiters(*eh);
            }
        }
        ret_stdcall(c, 5, 1);
    });
    reg("WriteFile", [](X86Context* c) {
        uint32_t hv = stack_arg(c, 0), buf = stack_arg(c, 1), nbytes = stack_arg(c, 2), wr_va = stack_arg(c, 3), ovl = stack_arg(c, 4);
        int fd = -1;
        if (hv == 0xFFFFFFF5u || hv == 1u) fd = STDOUT_FILENO;
        else if (hv == 0xFFFFFFF4u || hv == 2u) fd = STDERR_FILENO;
        else if (auto h = HandleTable::instance().get(hv)) fd = h->fd;
        if (fd < 0) { set_last_error(c, 6u); ret_stdcall(c, 5, 0); return; }
        ssize_t w = 0;
        if (ovl) {
            off_t off = static_cast<off_t>(mem_r32(ovl + 8)) | (static_cast<off_t>(mem_r32(ovl + 12)) << 32);
            w = write_all_eintr(fd, g_mem + buf, nbytes, true, off);
        } else {
            w = write_all_eintr(fd, g_mem + buf, nbytes, false, 0);
        }
        if (w < 0) { set_last_error(c, 5u); ret_stdcall(c, 5, 0); return; }
        if (wr_va) mem_w32(wr_va, static_cast<uint32_t>(w));
        if (ovl) {
            mem_w32(ovl + 0, 0u);
            mem_w32(ovl + 4, static_cast<uint32_t>(w));
            uint32_t hev = mem_r32(ovl + 16);
            if (auto eh = HandleTable::instance().get(hev)) {
                {
                    std::lock_guard<std::mutex> lk(eh->mtx);
                    eh->signaled = true;
                    if (eh->manual_reset) eh->cv.notify_all();
                    else eh->cv.notify_one();
                }
                notify_handle_multi_waiters(*eh);
            }
        }
        ret_stdcall(c, 5, 1);
    });
    reg("SetFilePointer", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        int32_t lo = static_cast<int32_t>(stack_arg(c, 1));
        uint32_t hi_va = stack_arg(c, 2), method = stack_arg(c, 3);
        if (!h || h->fd < 0) { ret_stdcall(c, 4, INVALID_HANDLE_VAL); return; }
        int64_t off = hi_va ? (static_cast<int64_t>(static_cast<int32_t>(mem_r32(hi_va))) << 32) | static_cast<uint32_t>(lo) : lo;
        int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
        off_t r = ::lseek(h->fd, off, whence);
        if (r < 0) { set_last_error(c, 25u); ret_stdcall(c, 4, INVALID_HANDLE_VAL); return; }
        if (hi_va) mem_w32(hi_va, static_cast<uint32_t>(static_cast<uint64_t>(r) >> 32));
        set_last_error(c, 0);
        ret_stdcall(c, 4, static_cast<uint32_t>(r));
    });
    reg("SetFilePointerEx", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        int64_t dist = static_cast<int64_t>(static_cast<uint64_t>(stack_arg(c, 1)) | (static_cast<uint64_t>(stack_arg(c, 2)) << 32));
        uint32_t out_va = stack_arg(c, 3), method = stack_arg(c, 4);
        if (!h || h->fd < 0) { ret_stdcall(c, 5, 0); return; }
        int whence = (method == 1) ? SEEK_CUR : (method == 2 ? SEEK_END : SEEK_SET);
        off_t r = ::lseek(h->fd, dist, whence);
        if (r < 0) { ret_stdcall(c, 5, 0); return; }
        if (out_va) mem_w64(out_va, static_cast<uint64_t>(r));
        ret_stdcall(c, 5, 1);
    });
    reg("GetFileSizeEx", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        uint32_t out_va = stack_arg(c, 1);
        struct stat st{};
        if (!h || h->fd < 0 || fstat(h->fd, &st) != 0) { ret_stdcall(c, 2, 0); return; }
        if (out_va) mem_w64(out_va, static_cast<uint64_t>(st.st_size));
        ret_stdcall(c, 2, 1);
    });
    reg("SetEndOfFile", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        if (!h || h->fd < 0) { ret_stdcall(c, 1, 0); return; }
        off_t pos = ::lseek(h->fd, 0, SEEK_CUR);
        ret_stdcall(c, 1, (pos >= 0 && ftruncate(h->fd, pos) == 0) ? 1u : 0u);
    });
    reg("FlushFileBuffers", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        if (h && h->fd >= 0) fsync(h->fd);
        ret_stdcall(c, 1, 1);
    });
    reg("GetFileAttributesA", [](X86Context* c) {
        std::string host = VFS::instance().resolve_path(read_guest_cstr(stack_arg(c, 0)), false);
        struct stat st{};
        if (stat(host.c_str(), &st) != 0) { set_last_error(c, 2u); ret_stdcall(c, 1, INVALID_HANDLE_VAL); return; }
        ret_stdcall(c, 1, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
    });
    reg("CreateDirectoryA", [](X86Context* c) {
        std::string host = VFS::instance().resolve_path(read_guest_cstr(stack_arg(c, 0)), true);
        std::error_code ec;
        if (fs::is_directory(host, ec)) { set_last_error(c, 183u); ret_stdcall(c, 2, 0); return; }
        bool ok = fs::create_directories(host, ec);
        set_last_error(c, ok ? 0u : 5u);
        ret_stdcall(c, 2, ok ? 1u : 0u);
    });
    reg("CreateDirectoryW", [](X86Context* c) {
        std::string host = VFS::instance().resolve_path(read_guest_wstr_utf8(stack_arg(c, 0)), true);
        std::error_code ec;
        if (fs::is_directory(host, ec)) { set_last_error(c, 183u); ret_stdcall(c, 2, 0); return; }
        bool ok = fs::create_directories(host, ec);
        set_last_error(c, ok ? 0u : 5u);
        ret_stdcall(c, 2, ok ? 1u : 0u);
    });
    reg("DeleteFileA", [](X86Context* c) {
        std::error_code ec;
        bool ok = fs::remove(VFS::instance().resolve_path(read_guest_cstr(stack_arg(c, 0)), false), ec);
        set_last_error(c, ok ? 0u : 2u);
        ret_stdcall(c, 1, ok ? 1u : 0u);
    });
    reg("DeleteFileW", [](X86Context* c) {
        std::error_code ec;
        bool ok = fs::remove(VFS::instance().resolve_path(read_guest_wstr_utf8(stack_arg(c, 0)), false), ec);
        set_last_error(c, ok ? 0u : 2u);
        ret_stdcall(c, 1, ok ? 1u : 0u);
    });
    reg("RemoveDirectoryW", [](X86Context* c) {
        std::error_code ec;
        bool ok = fs::remove(VFS::instance().resolve_path(read_guest_wstr_utf8(stack_arg(c, 0)), false), ec);
        set_last_error(c, ok ? 0u : 2u);
        ret_stdcall(c, 1, ok ? 1u : 0u);
    });
    reg("MoveFileW", [](X86Context* c) {
        std::error_code ec;
        fs::rename(VFS::instance().resolve_path(read_guest_wstr_utf8(stack_arg(c, 0)), false),
                   VFS::instance().resolve_path(read_guest_wstr_utf8(stack_arg(c, 1)), true), ec);
        set_last_error(c, ec ? 2u : 0u);
        ret_stdcall(c, 2, ec ? 0u : 1u);
    });
    auto do_find_first = [](X86Context* c, const std::string& pattern, uint32_t out_va, bool wide) -> uint32_t {
        std::string p = pattern;
        std::replace(p.begin(), p.end(), '\\', '/');
        auto slash = p.rfind('/');
        std::string dir_part = (slash != std::string::npos) ? p.substr(0, slash) : ".";
        std::string pat_part = (slash != std::string::npos) ? p.substr(slash + 1) : p;
        std::string host_dir = VFS::instance().resolve_path(dir_part, false);

        std::vector<std::string> matches;
        std::error_code ec;
        if (fs::is_directory(host_dir, ec)) {
            for (const auto& ent : fs::directory_iterator(host_dir, ec)) {
                std::string fn = ent.path().filename().string();
                if (match_wildcard(pat_part, fn)) matches.push_back(fn);
            }
        }
        if (matches.empty()) { set_last_error(c, 2u); return INVALID_HANDLE_VAL; }
        auto h = std::make_shared<WinHandle>();
        h->kind = HandleKind::Find;
        h->find_dir = host_dir;
        h->find_entries = std::move(matches);
        h->find_index = 1;
        if (wide) fill_find_data_w(out_va, h->find_dir, h->find_entries[0]);
        else fill_find_data_a(out_va, h->find_dir, h->find_entries[0]);
        return HandleTable::instance().alloc(h);
    };
    reg("FindFirstFileA", [do_find_first](X86Context* c) {
        ret_stdcall(c, 2, do_find_first(c, read_guest_cstr(stack_arg(c, 0)), stack_arg(c, 1), false));
    });
    reg("FindFirstFileW", [do_find_first](X86Context* c) {
        ret_stdcall(c, 2, do_find_first(c, read_guest_wstr_utf8(stack_arg(c, 0)), stack_arg(c, 1), true));
    });
    reg("FindNextFileW", [](X86Context* c) {
        auto h = HandleTable::instance().get(stack_arg(c, 0));
        uint32_t out_va = stack_arg(c, 1);
        if (!h || h->kind != HandleKind::Find || h->find_index >= h->find_entries.size()) {
            set_last_error(c, 18u); // ERROR_NO_MORE_FILES
            ret_stdcall(c, 2, 0);
            return;
        }
        fill_find_data_w(out_va, h->find_dir, h->find_entries[h->find_index++]);
        ret_stdcall(c, 2, 1);
    });
    reg("FindClose", [](X86Context* c) {
        ret_stdcall(c, 1, HandleTable::instance().close(stack_arg(c, 0)) ? 1u : 1u);
    });
    reg("GetCurrentDirectoryA", [](X86Context* c) {
        uint32_t len = stack_arg(c, 0), buf = stack_arg(c, 1);
        static const std::string kDir = "C:\\BurnoutParadise";
        if (!buf || len <= kDir.size()) {
            ret_stdcall(c, 2, static_cast<uint32_t>(kDir.size() + 1));
            return;
        }
        ret_stdcall(c, 2, write_guest_cstr(buf, len, kDir));
    });
    reg("GetFullPathNameA", [](X86Context* c) {
        std::string in = read_guest_cstr(stack_arg(c, 0));
        uint32_t len = stack_arg(c, 1), buf = stack_arg(c, 2), part = stack_arg(c, 3);
        std::string out = (in.size() >= 2 && in[1] == ':') ? in : ("C:\\BurnoutParadise\\" + in);
        if (!buf || len <= out.size()) {
            ret_stdcall(c, 4, static_cast<uint32_t>(out.size() + 1));
            return;
        }
        uint32_t n = write_guest_cstr(buf, len, out);
        if (part) {
            auto sl = out.find_last_of("\\/");
            mem_w32(part, (sl != std::string::npos) ? (buf + static_cast<uint32_t>(sl + 1)) : buf);
        }
        ret_stdcall(c, 4, n);
    });
    reg("GetLogicalDrives", [](X86Context* c) { ret_stdcall(c, 0, 1u << 2); }); // C:
    reg("GetDriveTypeA", [](X86Context* c) { ret_stdcall(c, 1, 3u); }); // DRIVE_FIXED
    reg("GetDiskFreeSpaceExA", [](X86Context* c) {
        uint32_t avail = stack_arg(c, 1), total = stack_arg(c, 2), freeb = stack_arg(c, 3);
        uint64_t gb = 100ULL * 1024ULL * 1024ULL * 1024ULL;
        if (avail) mem_w64(avail, gb);
        if (total) mem_w64(total, gb * 4);
        if (freeb) mem_w64(freeb, gb);
        ret_stdcall(c, 4, 1);
    });

    // ---- INI Profile API ----
    reg("GetPrivateProfileStringA", [](X86Context* c) {
        uint32_t sec_va = stack_arg(c, 0);
        uint32_t key_va = stack_arg(c, 1);
        std::string def = read_guest_cstr(stack_arg(c, 2));
        uint32_t buf = stack_arg(c, 3), cap = stack_arg(c, 4);
        std::string fn = read_guest_cstr(stack_arg(c, 5));
        if (!sec_va) {
            // Enumerate all section names (same as GetPrivateProfileSectionNamesA)
            auto names = VFS::instance().ini_get_section_names(fn);
            uint32_t pos = 0;
            if (buf && cap >= 2) {
                for (const auto& s : names) {
                    if (pos + s.size() + 2 > cap) {
                        uint32_t rem = (cap - 2 > pos) ? (cap - 2 - pos) : 0;
                        if (rem > 0) { std::memcpy(g_mem + buf + pos, s.data(), rem); pos += rem; }
                        g_mem[buf + pos] = 0; g_mem[buf + pos + 1] = 0;
                        ret_stdcall(c, 6, cap - 2);
                        return;
                    }
                    std::memcpy(g_mem + buf + pos, s.data(), s.size());
                    pos += static_cast<uint32_t>(s.size());
                    g_mem[buf + pos++] = 0;
                }
                if (pos == 0) { g_mem[buf] = 0; g_mem[buf + 1] = 0; }
                else g_mem[buf + pos] = 0;
            }
            ret_stdcall(c, 6, pos);
            return;
        }
        std::string sec = read_guest_cstr(sec_va);
        if (!key_va) {
            // Enumerate all key names in section
            auto entries = VFS::instance().ini_get_section(fn, sec);
            uint32_t pos = 0;
            if (buf && cap >= 2) {
                for (const auto& e : entries) {
                    auto eq = e.find('=');
                    std::string k = (eq != std::string::npos) ? e.substr(0, eq) : e;
                    if (pos + k.size() + 2 > cap) {
                        uint32_t rem = (cap - 2 > pos) ? (cap - 2 - pos) : 0;
                        if (rem > 0) { std::memcpy(g_mem + buf + pos, k.data(), rem); pos += rem; }
                        g_mem[buf + pos] = 0; g_mem[buf + pos + 1] = 0;
                        ret_stdcall(c, 6, cap - 2);
                        return;
                    }
                    std::memcpy(g_mem + buf + pos, k.data(), k.size());
                    pos += static_cast<uint32_t>(k.size());
                    g_mem[buf + pos++] = 0;
                }
                if (pos == 0) { g_mem[buf] = 0; g_mem[buf + 1] = 0; }
                else g_mem[buf + pos] = 0;
            }
            ret_stdcall(c, 6, pos);
            return;
        }
        std::string key = read_guest_cstr(key_va);
        std::string v = VFS::instance().ini_get_string(fn, sec, key, def);
        ret_stdcall(c, 6, write_guest_cstr(buf, cap, v));
    });
    reg("GetPrivateProfileIntA", [](X86Context* c) {
        std::string sec = read_guest_cstr(stack_arg(c, 0));
        std::string key = read_guest_cstr(stack_arg(c, 1));
        int32_t def = static_cast<int32_t>(stack_arg(c, 2));
        std::string fn = read_guest_cstr(stack_arg(c, 3));
        ret_stdcall(c, 4, static_cast<uint32_t>(VFS::instance().ini_get_int(fn, sec, key, def)));
    });
    reg("WritePrivateProfileStringA", [](X86Context* c) {
        uint32_t sec_va = stack_arg(c, 0);
        uint32_t key_va = stack_arg(c, 1);
        uint32_t val_va = stack_arg(c, 2);
        std::string fn = read_guest_cstr(stack_arg(c, 3));
        if (!sec_va) { ret_stdcall(c, 4, 1); return; }
        std::string sec = read_guest_cstr(sec_va);
        if (!key_va) {
            ret_stdcall(c, 4, VFS::instance().ini_delete_section(fn, sec) ? 1u : 0u);
            return;
        }
        std::string key = read_guest_cstr(key_va);
        if (!val_va) {
            ret_stdcall(c, 4, VFS::instance().ini_delete_key(fn, sec, key) ? 1u : 0u);
            return;
        }
        std::string val = read_guest_cstr(val_va);
        ret_stdcall(c, 4, VFS::instance().ini_write_string(fn, sec, key, val) ? 1u : 0u);
    });
    reg("GetPrivateProfileSectionNamesA", [](X86Context* c) {
        uint32_t buf = stack_arg(c, 0), cap = stack_arg(c, 1);
        std::string fn = read_guest_cstr(stack_arg(c, 2));
        auto names = VFS::instance().ini_get_section_names(fn);
        if (!buf || cap < 2) { ret_stdcall(c, 3, 0); return; }
        uint32_t pos = 0;
        for (const auto& s : names) {
            if (pos + s.size() + 2 > cap) {
                uint32_t rem = (cap - 2 > pos) ? (cap - 2 - pos) : 0;
                if (rem > 0) { std::memcpy(g_mem + buf + pos, s.data(), rem); pos += rem; }
                g_mem[buf + pos] = 0;
                g_mem[buf + pos + 1] = 0;
                ret_stdcall(c, 3, cap - 2);
                return;
            }
            std::memcpy(g_mem + buf + pos, s.data(), s.size());
            pos += static_cast<uint32_t>(s.size());
            g_mem[buf + pos++] = 0;
        }
        if (pos == 0) {
            g_mem[buf] = 0;
            g_mem[buf + 1] = 0;
        } else {
            g_mem[buf + pos] = 0;
        }
        ret_stdcall(c, 3, pos);
    });
    reg("GetPrivateProfileSectionA", [](X86Context* c) {
        std::string sec = read_guest_cstr(stack_arg(c, 0));
        uint32_t buf = stack_arg(c, 1), cap = stack_arg(c, 2);
        std::string fn = read_guest_cstr(stack_arg(c, 3));
        auto entries = VFS::instance().ini_get_section(fn, sec);
        if (!buf || cap < 2) { ret_stdcall(c, 4, 0); return; }
        uint32_t pos = 0;
        for (const auto& e : entries) {
            if (pos + e.size() + 2 > cap) {
                uint32_t rem = (cap - 2 > pos) ? (cap - 2 - pos) : 0;
                if (rem > 0) { std::memcpy(g_mem + buf + pos, e.data(), rem); pos += rem; }
                g_mem[buf + pos] = 0;
                g_mem[buf + pos + 1] = 0;
                ret_stdcall(c, 4, cap - 2);
                return;
            }
            std::memcpy(g_mem + buf + pos, e.data(), e.size());
            pos += static_cast<uint32_t>(e.size());
            g_mem[buf + pos++] = 0;
        }
        if (pos == 0) {
            g_mem[buf] = 0;
            g_mem[buf + 1] = 0;
        } else {
            g_mem[buf + pos] = 0;
        }
        ret_stdcall(c, 4, pos);
    });
    reg("WritePrivateProfileSectionA", [](X86Context* c) {
        std::string sec = read_guest_cstr(stack_arg(c, 0));
        uint32_t str_va = stack_arg(c, 1);
        std::string fn = read_guest_cstr(stack_arg(c, 2));
        if (!str_va) {
            ret_stdcall(c, 3, VFS::instance().ini_delete_section(fn, sec) ? 1u : 0u);
            return;
        }
        std::vector<std::string> entries;
        uint32_t p = str_va;
        while (g_mem[p] != 0) {
            std::string line = read_guest_cstr(p, 8192);
            p += static_cast<uint32_t>(line.size() + 1);
            if (!line.empty()) entries.push_back(line);
        }
        ret_stdcall(c, 3, VFS::instance().ini_write_section(fn, sec, entries) ? 1u : 0u);
    });

    // ---- Time ----
    reg("QueryPerformanceFrequency", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        if (va) mem_w64(va, 1000000000ULL); // 1 GHz (nanoseconds)
        ret_stdcall(c, 1, 1);
    });
    reg("QueryPerformanceCounter", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        uint64_t t_abs = mach_absolute_time();
        uint64_t now = (t_abs * g_tb_info.numer) / g_tb_info.denom;

        // Two-stage hybrid sleep-then-spin for Burnout's 60 Hz frame-limiter loop (func_0083A370 @ L_0083A3B0):
        // Stage 1 wakes ~1.5 ms early to absorb macOS timer coalescing without overshooting 16.67 ms (fixes 57.8 FPS drift);
        // Stage 2 steps down via short halving sleeps to 0.20 ms before the deadline, then yields the final 0.20 ms (+/-1 us precision).
        if (g_va_frame_limiter_qpc_ret != 0u && mem_r32(c->esp) == g_va_frame_limiter_qpc_ret &&
            c->esi != 0u && c->esi < 0xF0000000u) {
            static thread_local bool s_qos_set = false;
            if (!s_qos_set) {
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
                s_qos_set = true;
            }
            int64_t last_ns = static_cast<int64_t>(mem_r64(c->esi + 0x08u));
            int64_t period_ns = static_cast<int64_t>(mem_r64(c->esi + 0x28u));
            if (period_ns > 2000000 && period_ns <= 100000000) {
                int64_t deadline_ns = last_ns + period_ns;
                int64_t remaining_ns = deadline_ns - static_cast<int64_t>(now);
                constexpr int64_t kCoarseMarginNs = 1500000; // 1.5 ms absorbs macOS coalescing
                constexpr int64_t kFineTailNs     = 200000;  // 0.20 ms final precision tail
                if (remaining_ns > kFineTailNs && remaining_ns <= period_ns) {
                    uint64_t before_ns = now;
                    if (remaining_ns > kCoarseMarginNs) {
                        uint64_t sleep_ns = static_cast<uint64_t>(remaining_ns - kCoarseMarginNs);
                        uint64_t delta_ticks = static_cast<uint64_t>(
                            (static_cast<__uint128_t>(sleep_ns) * g_tb_info.denom) / g_tb_info.numer);
                        mach_wait_until(t_abs + delta_ticks);
                        t_abs = mach_absolute_time();
                        now = (t_abs * g_tb_info.numer) / g_tb_info.denom;
                        remaining_ns = deadline_ns - static_cast<int64_t>(now);
                    }
                    while (remaining_ns > kFineTailNs) {
                        uint64_t slice_ns = static_cast<uint64_t>((remaining_ns - kFineTailNs) / 2);
                        if (slice_ns < 50000ULL) slice_ns = 50000ULL;
                        if (slice_ns > 400000ULL) slice_ns = 400000ULL;
                        uint64_t delta_ticks = static_cast<uint64_t>(
                            (static_cast<__uint128_t>(slice_ns) * g_tb_info.denom) / g_tb_info.numer);
                        mach_wait_until(t_abs + delta_ticks);
                        t_abs = mach_absolute_time();
                        now = (t_abs * g_tb_info.numer) / g_tb_info.denom;
                        remaining_ns = deadline_ns - static_cast<int64_t>(now);
                    }
                    if (now > before_ns) record_frame_pacer_sleep_ns(now - before_ns);
                } else if (remaining_ns > 0 && remaining_ns <= kFineTailNs) {
#if defined(__aarch64__)
                    __asm__ volatile("yield");
#endif
                }
            }
        }

        if (va) mem_w64(va, now);
        ret_stdcall(c, 1, 1);
    });
    reg("GetTickCount", [](X86Context* c) {
        uint32_t ret_va = mem_r32(c->esp);
        uint64_t ms = now_ns() / 1000000ULL;
        // Gate busy-wait sleep specifically to AutosaveThread (func_007E1EB0 -> 0x007E1FB6)
        // and LoadThread (func_007E1FD0 -> 0x007E20D4) 1000ms display-hold spin loops so
        // legitimate GetTickCount bursts (DirtySDK, EAThread) never suffer spurious 5ms stalls.
        if ((g_va_autosave_tick_ret != 0u && ret_va == g_va_autosave_tick_ret) ||
            (g_va_loadthread_tick_ret != 0u && ret_va == g_va_loadthread_tick_ret)) {
            usleep(5000u);
            ms = now_ns() / 1000000ULL;
        }
        ret_stdcall(c, 0, static_cast<uint32_t>(ms));
    });
    auto adaptive_sleep_zero = []() {
        static thread_local uint64_t s_last_ns = 0;
        static thread_local uint32_t s_streak = 0;
        uint64_t t = now_ns();
        if (t - s_last_ns < 200000ULL) { // consecutive Sleep(0) within 200us = spin-wait loop
            s_streak++;
        } else {
            s_streak = 0;
        }
        s_last_ns = t;
        if (s_streak < 4u) sched_yield();
        else usleep(50u); // 0.05 ms micro-backoff eliminates 100% CPU swtch_pri trap burn
    };
    reg("Sleep", [adaptive_sleep_zero](X86Context* c) {
        uint32_t ms = stack_arg(c, 0);
        if (ms > 0) sleep_ms_64(ms);
        else adaptive_sleep_zero();
        ret_stdcall(c, 1, 0);
    });
    reg("SleepEx", [adaptive_sleep_zero](X86Context* c) {
        uint32_t ms = stack_arg(c, 0);
        uint32_t ret_va = mem_r32(c->esp);
        // CgsFileSystem::ReadComplete (func_008468B0 -> 0x00846901) enforces an artificial 2008-era
        // HDD/DVD bandwidth cap (~30 MB/s, sleeping ~33 ms per 1 MiB read chunk) that stalls boot
        // loading and delays TRK_UNIT world streaming while driving. Bypassing it matches unlimited
        // NVMe storage bandwidth (identical to when the rate cap field at esi+0x13C is 0).
        if (g_va_read_complete_sleep_ret != 0u && ret_va == g_va_read_complete_sleep_ret) {
            ret_stdcall(c, 2, 0);
            return;
        }
        // CgsFileSystem:p_hdd empty-queue fallback and shutdown poll
        // sleep 15 ms; capping to 1 ms removes I/O wakeup bubbles without raising idle wakeups
        // (normal idle waits block inside WaitForSingleObject(sem, INFINITE)).
        if (ms == 15u && ((g_va_hdd_empty_sleep_ret != 0u && ret_va == g_va_hdd_empty_sleep_ret) ||
                          (g_va_hdd_shutdown_sleep_ret != 0u && ret_va == g_va_hdd_shutdown_sleep_ret))) {
            ms = 1u;
        }
        if (ms > 0) sleep_ms_64(ms);
        else adaptive_sleep_zero();
        ret_stdcall(c, 2, 0);
    });
    reg("GetSystemTimeAsFileTime", [](X86Context* c) {
        struct timeval tv{};
        gettimeofday(&tv, nullptr);
        uint32_t va = stack_arg(c, 0);
        if (va) mem_w64(va, unix_to_filetime(tv.tv_sec, static_cast<uint32_t>(tv.tv_usec)));
        ret_stdcall(c, 1, 0);
    });
    reg("GetSystemTime", [](X86Context* c) {
        struct timeval tv{};
        gettimeofday(&tv, nullptr);
        struct tm g{};
        gmtime_r(&tv.tv_sec, &g);
        fill_systemtime(stack_arg(c, 0), g, static_cast<uint16_t>(tv.tv_usec / 1000));
        ret_stdcall(c, 1, 0);
    });
    reg("GetLocalTime", [](X86Context* c) {
        struct timeval tv{};
        gettimeofday(&tv, nullptr);
        struct tm l{};
        localtime_r(&tv.tv_sec, &l);
        fill_systemtime(stack_arg(c, 0), l, static_cast<uint16_t>(tv.tv_usec / 1000));
        ret_stdcall(c, 1, 0);
    });
    reg("FileTimeToLocalFileTime", [](X86Context* c) {
        uint32_t in = stack_arg(c, 0), out = stack_arg(c, 1);
        if (in && out) mem_w64(out, mem_r64(in));
        ret_stdcall(c, 2, 1);
    });
    reg("FileTimeToSystemTime", [](X86Context* c) {
        uint32_t in = stack_arg(c, 0), out = stack_arg(c, 1);
        uint64_t ft = in ? mem_r64(in) : 0;
        constexpr uint64_t EPOCH_DIFF = 116444736000000000ULL;
        time_t sec = (ft > EPOCH_DIFF) ? static_cast<time_t>((ft - EPOCH_DIFF) / 10000000ULL) : 0;
        struct tm g{};
        gmtime_r(&sec, &g);
        fill_systemtime(out, g, 0);
        ret_stdcall(c, 2, 1);
    });
    reg("SystemTimeToFileTime", [](X86Context* c) {
        uint32_t in = stack_arg(c, 0), out = stack_arg(c, 1);
        struct tm t{};
        if (in) {
            t.tm_year = mem_r16(in + 0) - 1900;
            t.tm_mon  = mem_r16(in + 2) - 1;
            t.tm_mday = mem_r16(in + 6);
            t.tm_hour = mem_r16(in + 8);
            t.tm_min  = mem_r16(in + 10);
            t.tm_sec  = mem_r16(in + 12);
        }
        if (out) mem_w64(out, unix_to_filetime(timegm(&t), 0));
        ret_stdcall(c, 2, 1);
    });
    reg("GetTimeZoneInformation", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        if (va) std::memset(g_mem + va, 0, 172);
        ret_stdcall(c, 1, 0);
    });

    // ---- Modules / DLLs / Startup / Process ----
    reg("GetModuleHandleA", [](X86Context* c) {
        uint32_t nm_va = stack_arg(c, 0);
        if (nm_va == 0) { ret_stdcall(c, 1, GuestMemory::instance().image_base()); return; }
        std::string nm = read_guest_cstr(nm_va);
        std::string l = nm;
        for (char& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (l.find("burnout") != std::string::npos) { ret_stdcall(c, 1, GuestMemory::instance().image_base()); return; }
        if (l.find("kernel32") != std::string::npos) { ret_stdcall(c, 1, 0x70010000u); return; }
        if (l.find("user32") != std::string::npos)   { ret_stdcall(c, 1, 0x70020000u); return; }
        if (l.find("gdi32") != std::string::npos)    { ret_stdcall(c, 1, 0x70030000u); return; }
        if (l.find("d3d9") != std::string::npos)     { ret_stdcall(c, 1, 0x70040000u); return; }
        ret_stdcall(c, 1, 0);
    });
    reg("LoadLibraryA", [](X86Context* c) {
        std::string nm = read_guest_cstr(stack_arg(c, 0));
        std::string l = nm;
        for (char& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (l.find("kernel32") != std::string::npos) { ret_stdcall(c, 1, 0x70010000u); return; }
        if (l.find("user32") != std::string::npos)   { ret_stdcall(c, 1, 0x70020000u); return; }
        if (l.find("gdi32") != std::string::npos)    { ret_stdcall(c, 1, 0x70030000u); return; }
        if (l.find("oleaut32") != std::string::npos) { ret_stdcall(c, 1, 0x70050000u); return; }
        // Optional third-party DLLs like nvapi.dll return NULL cleanly
        ret_stdcall(c, 1, 0);
    });
    reg("LoadLibraryExA", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    reg("FreeLibrary", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    reg("GetProcAddress", [](X86Context* c) {
        uint32_t hmod = stack_arg(c, 0);
        uint32_t proc_va = stack_arg(c, 1);
        if (proc_va < 0x10000u) { ret_stdcall(c, 2, 0); return; }
        std::string fname = read_guest_cstr(proc_va);
        const char* dll = (hmod == 0x70010000u) ? "KERNEL32.dll"
                        : (hmod == 0x70020000u) ? "USER32.dll"
                        : (hmod == 0x70030000u) ? "GDI32.dll"
                        : (hmod == 0x70050000u) ? "OLEAUT32.dll" : "";
        uint32_t thunk = dll[0] ? Dispatch::instance().get_or_create_proc_thunk(dll, fname) : 0u;
        ret_stdcall(c, 2, thunk);
    });
    reg("GetModuleFileNameA", [](X86Context* c) {
        uint32_t buf = stack_arg(c, 1), cap = stack_arg(c, 2);
        ret_stdcall(c, 3, write_guest_cstr(buf, cap, "C:\\BurnoutParadise\\BurnoutParadise.exe"));
    });
    reg("GetCommandLineA", [](X86Context* c) {
        std::call_once(g_cmdline_once, []() {
            g_cmdline_va = GuestMemory::instance().alloc_cstr("\"C:\\BurnoutParadise\\BurnoutParadise.exe\"");
        });
        ret_stdcall(c, 0, g_cmdline_va);
    });
    reg("GetStartupInfoA", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        if (va) { std::memset(g_mem + va, 0, 68); mem_w32(va, 68); }
        ret_stdcall(c, 1, 0);
    });
    reg("GetEnvironmentStrings", [](X86Context* c) {
        std::call_once(g_env_a_once, []() {
            g_env_a_va = GuestMemory::instance().heap_alloc(64, true);
            std::memcpy(g_mem + g_env_a_va, "OS=Windows_NT\0\0", 15);
        });
        ret_stdcall(c, 0, g_env_a_va);
    });
    reg("GetEnvironmentStringsW", [](X86Context* c) {
        std::call_once(g_env_w_once, []() {
            g_env_w_va = GuestMemory::instance().heap_alloc(128, true);
            write_guest_wstr(g_env_w_va, 32, "OS=Windows_NT");
        });
        ret_stdcall(c, 0, g_env_w_va);
    });
    reg("FreeEnvironmentStringsA", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    reg("FreeEnvironmentStringsW", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    reg("GetEnvironmentVariableA", [](X86Context* c) {
        std::string nm = read_guest_cstr(stack_arg(c, 0));
        uint32_t buf = stack_arg(c, 1), cap = stack_arg(c, 2);
        if (const char* v = std::getenv(nm.c_str())) {
            ret_stdcall(c, 3, write_guest_cstr(buf, cap, v));
            return;
        }
        set_last_error(c, 203u);
        ret_stdcall(c, 3, 0);
    });
    reg("SetEnvironmentVariableA", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    reg("SetEnvironmentVariableW", [](X86Context* c) { ret_stdcall(c, 2, 1); });

    // ---- System Info / Errors / Process Exit ----
    reg("GetLastError", [](X86Context* c) { ret_stdcall(c, 0, get_last_error(c)); });
    reg("SetLastError", [](X86Context* c) { set_last_error(c, stack_arg(c, 0)); ret_stdcall(c, 1, 0); });
    reg("GetVersionExA", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        if (va) {
            uint32_t sz = mem_r32(va);
            if (sz >= 148) {
                mem_w32(va + 4, 6);    // Vista / Win7 major
                mem_w32(va + 8, 1);    // minor
                mem_w32(va + 12, 7601);
                mem_w32(va + 16, 2);   // VER_PLATFORM_WIN32_NT
                write_guest_cstr(va + 20, 128, "Service Pack 1");
            }
        }
        ret_stdcall(c, 1, 1);
    });
    reg("GetSystemInfo", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0);
        if (va) {
            std::memset(g_mem + va, 0, 36);
            mem_w32(va + 4, 4096);        // dwPageSize
            mem_w32(va + 8, 0x00010000u); // lpMinimumApplicationAddress
            mem_w32(va + 12, 0x7FFEFFFFu);
            mem_w32(va + 16, 0xFFu);      // ActiveProcessorMask (8 CPUs)
            mem_w32(va + 20, 8u);         // dwNumberOfProcessors
            mem_w32(va + 24, 586u);       // PROCESSOR_INTEL_PENTIUM
            mem_w32(va + 28, 65536u);     // dwAllocationGranularity
            mem_w16(va + 32, 6u);         // wProcessorLevel
        }
        ret_stdcall(c, 1, 0);
    });
    reg("IsProcessorFeaturePresent", [](X86Context* c) {
        uint32_t f = stack_arg(c, 0);
        // Report SSE (6), SSE2 (10), MMX (3), RDTSC (8), CMPXCHG8B (4)
        bool yes = (f == 3 || f == 4 || f == 6 || f == 8 || f == 10);
        ret_stdcall(c, 1, yes ? 1u : 0u);
    });
    reg("IsDebuggerPresent", [](X86Context* c) { ret_stdcall(c, 0, 0); });
    reg("OutputDebugStringA", [](X86Context* c) {
        std::string s = read_guest_cstr(stack_arg(c, 0));
        std::fprintf(stderr, "[DBG] %s", s.c_str());
        if (s.empty() || s.back() != '\n') std::fputc('\n', stderr);
        ret_stdcall(c, 1, 0);
    });
    reg("ExitProcess", [](X86Context* c) {
        uint32_t code = stack_arg(c, 0);
        std::fprintf(stderr, "[KERNEL32] ExitProcess(%u)\n", code);
        std::exit(static_cast<int>(code));
    });
    reg("TerminateProcess", [](X86Context* c) {
        uint32_t code = stack_arg(c, 1);
        std::fprintf(stderr, "[KERNEL32] TerminateProcess(%u)\n", code);
        std::exit(static_cast<int>(code));
    });
    reg("CreateProcessA", [](X86Context* c) { ret_stdcall(c, 10, 0); });
    reg("GetExitCodeProcess", [](X86Context* c) {
        uint32_t out = stack_arg(c, 1);
        if (out) mem_w32(out, 0);
        ret_stdcall(c, 2, 1);
    });
    reg("CreatePipe", [](X86Context* c) { ret_stdcall(c, 4, 0); });

    // ---- StdIO / Console ----
    reg("GetStdHandle", [](X86Context* c) {
        uint32_t n = stack_arg(c, 0);
        ret_stdcall(c, 1, n);
    });
    reg("SetStdHandle", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    reg("GetFileType", [](X86Context* c) {
        uint32_t hv = stack_arg(c, 0);
        if (hv == 0xFFFFFFF6u || hv == 0xFFFFFFF5u || hv == 0xFFFFFFF4u || hv <= 2u) {
            ret_stdcall(c, 1, 2u); // FILE_TYPE_CHAR
            return;
        }
        auto h = HandleTable::instance().get(hv);
        if (h && h->kind == HandleKind::File) {
            ret_stdcall(c, 1, 1u); // FILE_TYPE_DISK
            return;
        }
        ret_stdcall(c, 1, 2u);
    });
    reg("SetHandleCount", [](X86Context* c) { ret_stdcall(c, 1, stack_arg(c, 0)); });
    reg("GetConsoleMode", [](X86Context* c) { ret_stdcall(c, 2, 0); });
    reg("GetConsoleCP", [](X86Context* c) { ret_stdcall(c, 0, 1252u); });
    reg("GetConsoleOutputCP", [](X86Context* c) { ret_stdcall(c, 0, 1252u); });
    reg("WriteConsoleA", [](X86Context* c) {
        uint32_t buf = stack_arg(c, 1), len = stack_arg(c, 2), wr = stack_arg(c, 3);
        fwrite(g_mem + buf, 1, len, stderr);
        if (wr) mem_w32(wr, len);
        ret_stdcall(c, 5, 1);
    });
    reg("WriteConsoleW", [](X86Context* c) {
        uint32_t buf = stack_arg(c, 1), len = stack_arg(c, 2), wr = stack_arg(c, 3);
        std::string s = read_guest_wstr_utf8(buf, len);
        fwrite(s.data(), 1, s.size(), stderr);
        if (wr) mem_w32(wr, len);
        ret_stdcall(c, 5, 1);
    });

    // ---- Strings, Locale & Codepage ----
    reg("lstrlenA", [](X86Context* c) { ret_stdcall(c, 1, static_cast<uint32_t>(read_guest_cstr(stack_arg(c, 0), 65536).size())); });
    reg("lstrlenW", [](X86Context* c) {
        uint32_t va = stack_arg(c, 0), n = 0;
        if (va) while (mem_r16(va + n * 2u) != 0 && n < 65536) ++n;
        ret_stdcall(c, 1, n);
    });
    reg("lstrcmpA", [](X86Context* c) {
        int r = read_guest_cstr(stack_arg(c, 0)).compare(read_guest_cstr(stack_arg(c, 1)));
        ret_stdcall(c, 2, static_cast<uint32_t>(r));
    });
    reg("lstrcmpiA", [](X86Context* c) {
        std::string a = read_guest_cstr(stack_arg(c, 0)), b = read_guest_cstr(stack_arg(c, 1));
        for (char& ch : a) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        for (char& ch : b) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        ret_stdcall(c, 2, static_cast<uint32_t>(a.compare(b)));
    });
    reg("lstrcmpW", [](X86Context* c) {
        int r = read_guest_wstr_utf8(stack_arg(c, 0)).compare(read_guest_wstr_utf8(stack_arg(c, 1)));
        ret_stdcall(c, 2, static_cast<uint32_t>(r));
    });
    reg("MultiByteToWideChar", [](X86Context* c) {
        uint32_t cp = stack_arg(c, 0);
        uint32_t src = stack_arg(c, 2);
        int32_t slen = static_cast<int32_t>(stack_arg(c, 3));
        uint32_t dst = stack_arg(c, 4);
        int32_t dcap = static_cast<int32_t>(stack_arg(c, 5));
        if (!src || slen == 0) { ret_stdcall(c, 6, 0); return; }
        std::string s = (slen < 0) ? read_guest_cstr(src) : std::string(reinterpret_cast<const char*>(g_mem + src), static_cast<size_t>(slen));
        std::vector<uint16_t> out;
        out.reserve(s.size() + 1);
        if (cp == 65001u) { // CP_UTF8
            size_t i = 0;
            while (i < s.size()) {
                uint8_t b = static_cast<uint8_t>(s[i]);
                uint32_t u = b;
                if ((b & 0x80u) == 0) { ++i; }
                else if ((b & 0xE0u) == 0xC0u && i + 1 < s.size()) {
                    u = ((b & 0x1Fu) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu); i += 2;
                } else if ((b & 0xF0u) == 0xE0u && i + 2 < s.size()) {
                    u = ((b & 0x0Fu) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6) | (static_cast<uint8_t>(s[i + 2]) & 0x3Fu); i += 3;
                } else if ((b & 0xF8u) == 0xF0u && i + 3 < s.size()) {
                    u = ((b & 0x07u) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 12) | ((static_cast<uint8_t>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<uint8_t>(s[i + 3]) & 0x3Fu); i += 4;
                } else { u = '?'; ++i; }
                if (u <= 0xFFFFu) out.push_back(static_cast<uint16_t>(u));
                else { u -= 0x10000u; out.push_back(static_cast<uint16_t>(0xD800u | (u >> 10))); out.push_back(static_cast<uint16_t>(0xDC00u | (u & 0x3FFu))); }
            }
        } else {
            for (unsigned char ch : s) out.push_back(ch);
        }
        if (slen < 0) out.push_back(0);
        uint32_t needed = static_cast<uint32_t>(out.size());
        if (dcap == 0 || dst == 0) { ret_stdcall(c, 6, needed); return; }
        if (static_cast<uint32_t>(dcap) < needed) {
            set_last_error(c, 122u); // ERROR_INSUFFICIENT_BUFFER
            ret_stdcall(c, 6, 0);
            return;
        }
        for (uint32_t i = 0; i < needed; ++i) mem_w16(dst + i * 2u, out[i]);
        ret_stdcall(c, 6, needed);
    });
    reg("WideCharToMultiByte", [](X86Context* c) {
        uint32_t cp = stack_arg(c, 0);
        uint32_t src = stack_arg(c, 2);
        int32_t slen = static_cast<int32_t>(stack_arg(c, 3));
        uint32_t dst = stack_arg(c, 4);
        int32_t dcap = static_cast<int32_t>(stack_arg(c, 5));
        if (!src || slen == 0) { ret_stdcall(c, 8, 0); return; }
        std::string s;
        size_t wlen = 0;
        if (slen < 0) { while (mem_r16(src + wlen * 2u) != 0 && wlen < 65536) ++wlen; }
        else wlen = static_cast<size_t>(slen);
        if (cp == 65001u) {
            s = read_guest_wstr_utf8(src, wlen);
        } else {
            s.reserve(wlen);
            for (size_t i = 0; i < wlen; ++i) {
                uint16_t w = mem_r16(src + static_cast<uint32_t>(i * 2u));
                s.push_back((w < 256u) ? static_cast<char>(w) : '?');
            }
        }
        uint32_t needed = static_cast<uint32_t>(s.size() + (slen < 0 ? 1 : 0));
        if (dcap == 0 || dst == 0) { ret_stdcall(c, 8, needed); return; }
        if (static_cast<uint32_t>(dcap) < needed) {
            set_last_error(c, 122u); // ERROR_INSUFFICIENT_BUFFER
            ret_stdcall(c, 8, 0);
            return;
        }
        if (!s.empty()) std::memcpy(g_mem + dst, s.data(), s.size());
        if (slen < 0) g_mem[dst + s.size()] = 0;
        ret_stdcall(c, 8, needed);
    });
    reg("GetACP", [](X86Context* c) { ret_stdcall(c, 0, 1252u); });
    reg("GetOEMCP", [](X86Context* c) { ret_stdcall(c, 0, 437u); });
    reg("IsValidCodePage", [](X86Context* c) { ret_stdcall(c, 1, 1); });
    reg("IsDBCSLeadByte", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    reg("GetCPInfo", [](X86Context* c) {
        uint32_t va = stack_arg(c, 1);
        if (va) { std::memset(g_mem + va, 0, 20); mem_w32(va, 1u); g_mem[va + 4] = '?'; }
        ret_stdcall(c, 2, 1);
    });
    reg("GetUserDefaultLCID", [](X86Context* c) { ret_stdcall(c, 0, 0x0409u); }); // en-US
    reg("GetThreadLocale", [](X86Context* c) { ret_stdcall(c, 0, 0x0409u); });
    reg("IsValidLocale", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    reg("EnumSystemLocalesA", [](X86Context* c) { ret_stdcall(c, 2, 1); });
    reg("GetLocaleInfoA", [](X86Context* c) {
        uint32_t lctype = stack_arg(c, 1) & 0xFFFFu, buf = stack_arg(c, 2), cap = stack_arg(c, 3);
        const char* val = "1252";
        if (lctype == 0x1001u || lctype == 0x0001u) val = "ENU";
        else if (lctype == 0x000Eu) val = ".";
        else if (lctype == 0x000Fu) val = ",";
        if (cap == 0) { ret_stdcall(c, 4, static_cast<uint32_t>(std::strlen(val) + 1)); return; }
        ret_stdcall(c, 4, write_guest_cstr(buf, cap, val) + 1);
    });
    reg("GetLocaleInfoW", [](X86Context* c) {
        uint32_t lctype = stack_arg(c, 1) & 0xFFFFu, buf = stack_arg(c, 2), cap = stack_arg(c, 3);
        const char* val = "1252";
        if (lctype == 0x1001u || lctype == 0x0001u) val = "ENU";
        else if (lctype == 0x000Eu) val = ".";
        else if (lctype == 0x000Fu) val = ",";
        if (cap == 0 || !buf) { ret_stdcall(c, 4, static_cast<uint32_t>(std::strlen(val) + 1)); return; }
        ret_stdcall(c, 4, write_guest_wstr(buf, cap, val) + 1);
    });
    reg("GetStringTypeA", [](X86Context* c) {
        uint32_t src = stack_arg(c, 2);
        int32_t cnt = static_cast<int32_t>(stack_arg(c, 3));
        uint32_t dst = stack_arg(c, 4);
        if (!src || !dst) { ret_stdcall(c, 5, 0); return; }
        if (cnt < 0) cnt = static_cast<int32_t>(read_guest_cstr(src).size() + 1);
        for (int32_t i = 0; i < cnt; ++i) {
            unsigned char ch = g_mem[src + i];
            uint16_t t = 0;
            if (std::isupper(ch)) t |= 0x0001u | 0x0100u;
            if (std::islower(ch)) t |= 0x0002u | 0x0100u;
            if (std::isdigit(ch)) t |= 0x0004u;
            if (std::isspace(ch)) t |= 0x0008u;
            if (std::ispunct(ch)) t |= 0x0010u;
            if (std::iscntrl(ch)) t |= 0x0020u;
            if (ch == ' ' || ch == '\t') t |= 0x0040u;
            if (std::isxdigit(ch)) t |= 0x0080u;
            mem_w16(dst + static_cast<uint32_t>(i * 2), t);
        }
        ret_stdcall(c, 5, 1);
    });
    reg("GetStringTypeW", [](X86Context* c) {
        uint32_t src = stack_arg(c, 1);
        int32_t cnt = static_cast<int32_t>(stack_arg(c, 2));
        uint32_t dst = stack_arg(c, 3);
        if (!src || !dst) { ret_stdcall(c, 4, 0); return; }
        if (cnt < 0) { cnt = 0; while (mem_r16(src + cnt * 2u)) ++cnt; ++cnt; }
        for (int32_t i = 0; i < cnt; ++i) {
            uint16_t w = mem_r16(src + static_cast<uint32_t>(i * 2));
            unsigned char ch = (w < 128) ? static_cast<unsigned char>(w) : 0;
            uint16_t t = 0;
            if (std::isupper(ch)) t |= 0x0001u | 0x0100u;
            if (std::islower(ch)) t |= 0x0002u | 0x0100u;
            if (std::isdigit(ch)) t |= 0x0004u;
            if (std::isspace(ch)) t |= 0x0008u;
            if (std::ispunct(ch)) t |= 0x0010u;
            if (std::iscntrl(ch)) t |= 0x0020u;
            if (ch == ' ' || ch == '\t') t |= 0x0040u;
            if (std::isxdigit(ch)) t |= 0x0080u;
            mem_w16(dst + static_cast<uint32_t>(i * 2), t);
        }
        ret_stdcall(c, 4, 1);
    });
    reg("LCMapStringA", [](X86Context* c) {
        uint32_t flags = stack_arg(c, 1), src = stack_arg(c, 2);
        int32_t slen = static_cast<int32_t>(stack_arg(c, 3));
        uint32_t dst = stack_arg(c, 4), dlen = stack_arg(c, 5);
        std::string s = (slen < 0) ? read_guest_cstr(src) : std::string(reinterpret_cast<const char*>(g_mem + src), static_cast<size_t>(slen));
        uint32_t need = static_cast<uint32_t>(s.size() + (slen < 0 ? 1 : 0));
        if (dlen == 0 || dst == 0) { ret_stdcall(c, 6, need); return; }
        for (size_t i = 0; i < s.size() && i < dlen; ++i) {
            unsigned char ch = static_cast<unsigned char>(s[i]);
            if (flags & 0x0100u) ch = static_cast<unsigned char>(std::tolower(ch));
            if (flags & 0x0200u) ch = static_cast<unsigned char>(std::toupper(ch));
            g_mem[dst + i] = ch;
        }
        if (slen < 0 && s.size() < dlen) g_mem[dst + s.size()] = 0;
        ret_stdcall(c, 6, std::min(need, dlen));
    });
    reg("LCMapStringW", [](X86Context* c) {
        uint32_t flags = stack_arg(c, 1), src = stack_arg(c, 2);
        int32_t slen = static_cast<int32_t>(stack_arg(c, 3));
        uint32_t dst = stack_arg(c, 4), dlen = stack_arg(c, 5);
        if (slen < 0) { slen = 0; while (mem_r16(src + slen * 2u)) ++slen; ++slen; }
        if (dlen == 0 || dst == 0) { ret_stdcall(c, 6, static_cast<uint32_t>(slen)); return; }
        for (int32_t i = 0; i < slen && static_cast<uint32_t>(i) < dlen; ++i) {
            uint16_t w = mem_r16(src + static_cast<uint32_t>(i * 2));
            if (w < 128) {
                if (flags & 0x0100u) w = static_cast<uint16_t>(std::tolower(w));
                if (flags & 0x0200u) w = static_cast<uint16_t>(std::toupper(w));
            }
            mem_w16(dst + static_cast<uint32_t>(i * 2), w);
        }
        ret_stdcall(c, 6, std::min<uint32_t>(static_cast<uint32_t>(slen), dlen));
    });
    reg("CompareStringA", [](X86Context* c) {
        uint32_t flags = stack_arg(c, 1), s1 = stack_arg(c, 2), s2 = stack_arg(c, 4);
        int32_t c1 = static_cast<int32_t>(stack_arg(c, 3)), c2 = static_cast<int32_t>(stack_arg(c, 5));
        std::string a = (!s1) ? "" : ((c1 < 0) ? read_guest_cstr(s1) : std::string(reinterpret_cast<const char*>(g_mem + s1), static_cast<size_t>(c1)));
        std::string b = (!s2) ? "" : ((c2 < 0) ? read_guest_cstr(s2) : std::string(reinterpret_cast<const char*>(g_mem + s2), static_cast<size_t>(c2)));
        if (flags & 1u) {
            for (char& ch : a) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            for (char& ch : b) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        int cmp = a.compare(b);
        ret_stdcall(c, 6, cmp < 0 ? 1u : (cmp == 0 ? 2u : 3u));
    });
    reg("CompareStringW", [](X86Context* c) {
        uint32_t flags = stack_arg(c, 1), s1 = stack_arg(c, 2), s2 = stack_arg(c, 4);
        int32_t c1 = static_cast<int32_t>(stack_arg(c, 3)), c2 = static_cast<int32_t>(stack_arg(c, 5));
        std::string a = (!s1) ? "" : ((c1 < 0) ? read_guest_wstr_utf8(s1) : read_guest_wstr_utf8(s1, static_cast<size_t>(c1)));
        std::string b = (!s2) ? "" : ((c2 < 0) ? read_guest_wstr_utf8(s2) : read_guest_wstr_utf8(s2, static_cast<size_t>(c2)));
        if (flags & 1u) {
            for (char& ch : a) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            for (char& ch : b) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        int cmp = a.compare(b);
        ret_stdcall(c, 6, cmp < 0 ? 1u : (cmp == 0 ? 2u : 3u));
    });
    reg("FormatMessageA", [](X86Context* c) { ret_stdcall(c, 7, 0); });
    reg("MulDiv", [](X86Context* c) {
        int64_t n = static_cast<int32_t>(stack_arg(c, 0));
        int64_t m = static_cast<int32_t>(stack_arg(c, 1));
        int64_t dv = static_cast<int32_t>(stack_arg(c, 2));
        ret_stdcall(c, 3, dv ? static_cast<uint32_t>(static_cast<int32_t>((n * m) / dv)) : 0xFFFFFFFFu);
    });

    // ---- Resources / SEH ----
    static std::mutex g_rsrc_mtx;
    static std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> g_rsrc_map; // hrsrc_va -> {data_va, size}

    auto find_pe_resource = [](uint32_t hmod, uint32_t lp_name, uint32_t lp_type) -> uint32_t {
        uint32_t base = (hmod == 0 || hmod == 0x00400000u) ? 0x00400000u : hmod;
        if (mem_r16(base) != 0x5A4Du) return 0; // "MZ"
        uint32_t pe_off = mem_r32(base + 0x3Cu);
        if (mem_r32(base + pe_off) != 0x00004550u) return 0; // "PE\0\0"
        uint32_t rsrc_rva = mem_r32(base + pe_off + 24u + 96u + 2u * 8u);
        uint32_t rsrc_sz  = mem_r32(base + pe_off + 24u + 96u + 2u * 8u + 4u);
        if (!rsrc_rva || !rsrc_sz) return 0;
        uint32_t rsrc_base = base + rsrc_rva;

        auto to_upper_str = [](std::string s) {
            for (char& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
            return s;
        };

        auto lookup_level = [&](uint32_t dir_va, uint32_t target, bool any_first) -> uint32_t {
            uint16_t n_named = mem_r16(dir_va + 12u);
            uint16_t n_id    = mem_r16(dir_va + 14u);
            uint32_t total = static_cast<uint32_t>(n_named) + static_cast<uint32_t>(n_id);
            if (any_first && total > 0) {
                return mem_r32(dir_va + 16u + 4u);
            }
            bool want_id = (target < 0x10000u);
            uint32_t want_id_val = target;
            std::string want_name;
            if (!want_id) {
                want_name = read_guest_cstr(target);
                if (!want_name.empty() && want_name[0] == '#') {
                    want_id = true;
                    want_id_val = static_cast<uint32_t>(std::strtoul(want_name.c_str() + 1, nullptr, 10));
                } else {
                    want_name = to_upper_str(want_name);
                }
            }
            for (uint32_t i = 0; i < total; ++i) {
                uint32_t eo = dir_va + 16u + i * 8u;
                uint32_t name_or_id = mem_r32(eo);
                uint32_t data_off   = mem_r32(eo + 4u);
                if (name_or_id & 0x80000000u) {
                    if (!want_id) {
                        uint32_t so = rsrc_base + (name_or_id & 0x7FFFFFFFu);
                        uint16_t slen = mem_r16(so);
                        std::string entry_name;
                        entry_name.reserve(slen);
                        for (uint16_t k = 0; k < slen; ++k) {
                            entry_name.push_back(static_cast<char>(mem_r16(so + 2u + k * 2u) & 0xFFu));
                        }
                        if (to_upper_str(entry_name) == want_name) return data_off;
                    }
                } else {
                    if (want_id && name_or_id == want_id_val) return data_off;
                }
            }
            return 0;
        };

        uint32_t off1 = lookup_level(rsrc_base, lp_type, false);
        if (!(off1 & 0x80000000u)) return 0;
        uint32_t off2 = lookup_level(rsrc_base + (off1 & 0x7FFFFFFFu), lp_name, false);
        if (!(off2 & 0x80000000u)) return 0;
        uint32_t off3 = lookup_level(rsrc_base + (off2 & 0x7FFFFFFFu), 0, true);
        if (off3 == 0 || (off3 & 0x80000000u)) return 0;

        uint32_t entry_va = rsrc_base + off3;
        uint32_t data_rva = mem_r32(entry_va + 0u);
        uint32_t data_sz  = mem_r32(entry_va + 4u);
        {
            std::lock_guard<std::mutex> lk(g_rsrc_mtx);
            g_rsrc_map[entry_va] = { base + data_rva, data_sz };
        }
        return entry_va;
    };

    reg("FindResourceA", [find_pe_resource](X86Context* c) {
        uint32_t res = find_pe_resource(stack_arg(c, 0), stack_arg(c, 1), stack_arg(c, 2));
        if (!res) set_last_error(c, 1814u); // ERROR_RESOURCE_NAME_NOT_FOUND
        ret_stdcall(c, 3, res);
    });
    reg("LoadResource", [](X86Context* c) {
        uint32_t hrsrc = stack_arg(c, 1);
        std::lock_guard<std::mutex> lk(g_rsrc_mtx);
        ret_stdcall(c, 2, g_rsrc_map.count(hrsrc) ? hrsrc : 0u);
    });
    reg("LockResource", [](X86Context* c) {
        uint32_t hres = stack_arg(c, 0);
        std::lock_guard<std::mutex> lk(g_rsrc_mtx);
        auto it = g_rsrc_map.find(hres);
        ret_stdcall(c, 1, it != g_rsrc_map.end() ? it->second.first : 0u);
    });
    reg("SizeofResource", [](X86Context* c) {
        uint32_t hrsrc = stack_arg(c, 1);
        std::lock_guard<std::mutex> lk(g_rsrc_mtx);
        auto it = g_rsrc_map.find(hrsrc);
        ret_stdcall(c, 2, it != g_rsrc_map.end() ? it->second.second : 0u);
    });
    reg("SetUnhandledExceptionFilter", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    reg("UnhandledExceptionFilter", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    reg("RaiseException", [](X86Context* c) {
        uint32_t code = stack_arg(c, 0);
        if (code == 0x406D1388u) { // MSVC SetThreadName debugger exception -> capture exact Criterion thread name!
            uint32_t n_args = stack_arg(c, 2);
            uint32_t args_va = stack_arg(c, 3);
            if (n_args >= 3 && args_va >= 0x10000u && args_va < 0xF0000000u) {
                uint32_t dw_type = mem_r32(args_va + 0);
                uint32_t sz_name = mem_r32(args_va + 4);
                uint32_t dw_tid = mem_r32(args_va + 8);
                if (dw_type == 0x1000u && sz_name >= 0x10000u && sz_name < 0xF0000000u) {
                    std::string name = read_guest_cstr(sz_name);
                    if (!name.empty()) {
                        uint64_t target_mach = 0;
                        if (dw_tid == 0xFFFFFFFFu || dw_tid == c->thread_id) {
                            pthread_threadid_np(nullptr, &target_mach);
                            pthread_setname_np(name.c_str());
                        } else {
                            std::lock_guard<std::mutex> lk(g_tid_name_mtx);
                            g_guest_tid_names[dw_tid] = name;
                            auto it = g_guest_tid_to_mach.find(dw_tid);
                            if (it != g_guest_tid_to_mach.end()) target_mach = it->second;
                        }
                        if (target_mach) register_thread_label_for_tid(target_mach, name);
                    }
                }
            }
            ret_stdcall(c, 4, 0);
            return;
        }
        std::fprintf(stderr, "[KERNEL32] RaiseException(code=0x%08X)\n", code);
        ret_stdcall(c, 4, 0);
    });
    reg("RtlUnwind", [](X86Context* c) {
        ret_stdcall(c, 4, 0);
    });
}

}  // namespace bp::win32
