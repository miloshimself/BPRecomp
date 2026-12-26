#include "dispatch.h"
#include "macos_dialogs.h"
#include "memory.h"
#include "recomp_funcs.h"
#include "vfs.h"
#include "webcam_avfoundation.h"
#include "win32_common.h"

#include <execinfo.h>
#include <mach-o/dyld.h>
#include <signal.h>
#include <unistd.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static thread_local X86Context* g_crash_ctx = nullptr;

static void crash_handler(int sig, siginfo_t* info, void* /*uctx*/) {
    uintptr_t addr = reinterpret_cast<uintptr_t>(info ? info->si_addr : nullptr);
    uintptr_t base = reinterpret_cast<uintptr_t>(g_mem);
    if (base && addr >= base && addr < base + 0x100000000ULL) {
        std::fprintf(stderr, "\n[CRASH] Signal %d at host %p -> GUEST VA 0x%08llX\n",
                     sig, info->si_addr, static_cast<unsigned long long>(addr - base));
    } else {
        std::fprintf(stderr, "\n[CRASH] Signal %d at host %p (g_mem=%p)\n",
                     sig, info ? info->si_addr : nullptr, static_cast<void*>(g_mem));
    }
    if (g_crash_ctx) {
        auto* c = g_crash_ctx;
        std::fprintf(stderr, "  EAX=0x%08X EBX=0x%08X ECX=0x%08X EDX=0x%08X\n", c->eax, c->ebx, c->ecx, c->edx);
        std::fprintf(stderr, "  ESI=0x%08X EDI=0x%08X EBP=0x%08X ESP=0x%08X\n", c->esi, c->edi, c->ebp, c->esp);
    }
    void* bt[40];
    int n = backtrace(bt, 40);
    backtrace_symbols_fd(bt, n, STDERR_FILENO);
    _exit(128 + sig);
}

static void install_crash_handler() {
    struct sigaction sa{};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    sigaction(SIGALRM, &sa, nullptr);
}

static bool has_burnout_exe(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) return false;
    if (std::filesystem::exists(dir / "BurnoutParadise.exe", ec)) return true;
    for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        std::string n = ent.path().filename().string();
        std::transform(n.begin(), n.end(), n.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (n == "burnoutparadise.exe") return true;
    }
    return false;
}

static std::string read_saved_game_dir(const std::string& save_dir) {
    std::ifstream f(std::filesystem::path(save_dir) / "game_path.txt");
    std::string line;
    if (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
        }
        return line;
    }
    return {};
}

static void write_saved_game_dir(const std::string& save_dir, const std::string& game_dir) {
    std::error_code ec;
    std::filesystem::create_directories(save_dir, ec);
    std::ofstream f(std::filesystem::path(save_dir) / "game_path.txt", std::ios::trunc);
    if (f) f << game_dir << "\n";
}

static std::string auto_discover_game_dir(const std::string& save_dir) {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;

    char exe_buf[4096];
    uint32_t sz = sizeof(exe_buf);
    if (_NSGetExecutablePath(exe_buf, &sz) == 0) {
        std::error_code ec;
        fs::path exe_p = fs::weakly_canonical(exe_buf, ec);
        fs::path macos_dir = exe_p.parent_path();
        // Inside Burnout Paradise - The Ultimate Box.app/Contents/MacOS/BurnoutParadise
        if (macos_dir.filename() == "MacOS" && macos_dir.parent_path().filename() == "Contents") {
            fs::path contents_dir = macos_dir.parent_path();
            fs::path app_parent = contents_dir.parent_path().parent_path();
            candidates.push_back(contents_dir / "Resources" / "game");
            candidates.push_back(app_parent / "game");
        }
        candidates.push_back(macos_dir / "game");
    }
    candidates.push_back(fs::path("game"));
    candidates.push_back(fs::path(save_dir) / "game");
    std::string saved = read_saved_game_dir(save_dir);
    if (!saved.empty()) candidates.push_back(fs::path(saved));

    for (const auto& c : candidates) {
        std::error_code ec;
        if (has_burnout_exe(c)) {
            return fs::weakly_canonical(c, ec).string();
        }
    }
    return {};
}

int main(int argc, char** argv) {
    install_crash_handler();
    const char* home = std::getenv("HOME");
    std::string save_dir = home ? (std::string(home) + "/Library/Application Support/BurnoutParadise") : "/tmp/BurnoutParadise";

    std::string game_dir;
    int alarm_sec = 0;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--game-dir" && i + 1 < argc) game_dir = argv[++i];
        else if (a == "--timeout" && i + 1 < argc) alarm_sec = std::atoi(argv[++i]);
        else if (a == "--fullscreen" || a == "-f") unsetenv("BP_WINDOWED");
        else if (a == "--windowed" || a == "-w") setenv("BP_WINDOWED", "1", 1);
        else if (a == "--help" || a == "-h") {
            std::cout << "Burnout Paradise: The Ultimate Box (Native macOS ARM64 Static Recompilation)\n"
                      << "Usage: BurnoutParadise [--game-dir <path>] [--windowed] [--fullscreen] [--timeout <sec>]\n"
                      << "Shortcuts: Cmd+F / Option+Enter = toggle fullscreen, Cmd+Q = quit\n";
            return 0;
        }
    }
    if (game_dir.empty()) game_dir = auto_discover_game_dir(save_dir);
    while (alarm_sec == 0 && (game_dir.empty() || !has_burnout_exe(game_dir))) {
        std::string picked = bp::launcher::prompt_for_game_dir();
        if (picked.empty()) return 0;
        if (has_burnout_exe(picked)) {
            std::error_code ec;
            game_dir = std::filesystem::weakly_canonical(picked, ec).string();
            write_saved_game_dir(save_dir, game_dir);
            break;
        }
        bp::launcher::show_error_dialog(
            "BurnoutParadise.exe Not Found",
            "The selected folder does not contain BurnoutParadise.exe.\n\n"
            "Please choose the root folder of your Burnout Paradise: The Ultimate Box PC installation.");
    }
    if (game_dir.empty()) game_dir = "game";
    if (alarm_sec > 0) alarm(static_cast<unsigned>(alarm_sec));

    std::cerr << "=== Burnout Paradise: The Ultimate Box — Native macOS ARM64 Static Recompilation ===\n";
    std::cerr << "Game dir: " << game_dir << "\n";
    std::cerr << "Save dir: " << save_dir << "\n";

    // 1. Initialize VFS & ensure default Config.ini (defaulting to native macOS Retina resolution)
    auto desktop = bp::win32::get_native_desktop_mode();
    bp::win32::VFS::instance().init(game_dir, save_dir);
    bp::win32::VFS::instance().ensure_default_config(desktop.width, desktop.height);

    // 1b. Kick off background pre-warming of Metal GPU + MTLBinaryArchive + BPH7 ShaderCache,
    //     CoreAudio AudioUnit, and AVFoundation webcam discovery while PE & dispatch initialize.
    bp::win32::prewarm_d3d9_metal();
    bp::win32::prewarm_audio();
    bp::video::prewarm_webcam_enumeration();

    // 2. Reserve 4 GiB guest memory & load original BurnoutParadise.exe PE image
    auto& mem = bp::GuestMemory::instance();
    if (!mem.init()) return 1;
    std::string exe_path = bp::win32::VFS::instance().resolve_path("BurnoutParadise.exe", false);
    if (!mem.load_pe_image(exe_path)) {
        std::cerr << "Failed to load PE image from " << exe_path << "\n";
        if (alarm_sec == 0) {
            bp::launcher::show_error_dialog(
                "Failed to Load BurnoutParadise.exe",
                "Could not load a valid 32-bit PE image from:\n" + exe_path +
                "\n\nMake sure you selected a Burnout Paradise: The Ultimate Box (PC v1.1.0.0) folder.");
        }
        return 1;
    }

    // 3. Register all Win32 / DirectX / Audio / Input HLE handlers & initialize dispatch/IAT
    bp::win32::register_kernel32();
    bp::win32::register_user32_gdi();
    bp::win32::register_advapi_shell_com();
    bp::win32::register_winmm_net();
    bp::win32::register_d3d9();
    bp::win32::register_current_thread_label("BP_MainThread");
    bp::win32::register_audio();
    bp::win32::register_input();
    bp::Dispatch::instance().init();
    std::atexit(bp::win32::shutdown_d3d9_metal);
    std::atexit(bp::video::shutdown_webcam);

    // 4. Create main thread X86Context, stack, and TEB
    X86Context ctx{};
    ctx.fpu_cw = 0x037Fu;
    ctx.mxcsr = 0x1F80u;
    ctx.thread_id = 1u;
    uint32_t teb_va = 0;
    ctx.esp = mem.alloc_thread_stack_and_teb(1u, teb_va);
    ctx.fs_base = teb_va;
    g_crash_ctx = &ctx;

    std::cerr << "[Boot] Entering statically recompiled WinMainCRTStartup at 0x"
              << std::hex << g_recomp_entry_va << " (esp=0x" << ctx.esp
              << ", fs_base=0x" << ctx.fs_base << ")" << std::dec << "\n";

    // 5. Execute native statically-recompiled Burnout Paradise!
    push32(&ctx, 0x00000000u); // Sentinel return address
    bp::Dispatch::instance().call_va(&ctx, g_recomp_entry_va);

    std::cerr << "[Boot] Entry point returned with eax=" << ctx.eax << "\n";
    return static_cast<int>(ctx.eax);
}
