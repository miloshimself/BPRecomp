#include "win32_common.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bp::win32 {

namespace {

thread_local int g_wsa_last_error = 0;

mach_timebase_info_data_t g_mm_tb = [] {
    mach_timebase_info_data_t info{};
    mach_timebase_info(&info);
    return info;
}();

uint32_t mm_time_ms() {
    uint64_t ns = (mach_absolute_time() * g_mm_tb.numer) / g_mm_tb.denom;
    return static_cast<uint32_t>(ns / 1000000ULL);
}

int map_errno_to_wsa(int e) {
    switch (e) {
        case 0:            return 0;
        case EINTR:        return 10004; // WSAEINTR
        case EACCES:       return 10013; // WSAEACCES
        case EFAULT:       return 10014; // WSAEFAULT
        case EINVAL:       return 10022; // WSAEINVAL
        case EMFILE:       return 10024; // WSAEMFILE
        case EWOULDBLOCK:  return 10035; // WSAEWOULDBLOCK (== EAGAIN on macOS)
        case EINPROGRESS:  return 10036; // WSAEINPROGRESS
        case EALREADY:     return 10037; // WSAEALREADY
        case ENOTSOCK:     return 10038; // WSAENOTSOCK
        case EMSGSIZE:     return 10040; // WSAEMSGSIZE
        case EPROTONOSUPPORT: return 10043;
        case EOPNOTSUPP:   return 10045;
        case EAFNOSUPPORT: return 10047;
        case EADDRINUSE:   return 10048; // WSAEADDRINUSE
        case EADDRNOTAVAIL:return 10049; // WSAEADDRNOTAVAIL
        case ENETDOWN:     return 10050; // WSAENETDOWN
        case ENETUNREACH:  return 10051; // WSAENETUNREACH
        case ECONNABORTED: return 10053; // WSAECONNABORTED
        case ECONNRESET:
        case EPIPE:        return 10054; // WSAECONNRESET
        case ENOBUFS:      return 10055; // WSAENOBUFS
        case EISCONN:      return 10056; // WSAEISCONN
        case ENOTCONN:     return 10057; // WSAENOTCONN
        case ETIMEDOUT:    return 10060; // WSAETIMEDOUT
        case ECONNREFUSED: return 10061; // WSAECONNREFUSED
        case EHOSTUNREACH: return 10065; // WSAEHOSTUNREACH
        default:           return 10050;
    }
}

// Check whether a hostname is explicitly mapped in /etc/hosts (cached by mtime)
// so community revival servers (BurnoutHints / BPR / OpenSpy) work automatically.
bool is_host_in_etc_hosts(const std::string& host_lower) {
    static std::mutex s_hosts_mtx;
    static time_t s_last_mtime = 0;
    static std::unordered_set<std::string> s_hosts;

    std::lock_guard<std::mutex> lk(s_hosts_mtx);
    struct stat st{};
    if (::stat("/etc/hosts", &st) == 0 && st.st_mtime != s_last_mtime) {
        s_last_mtime = st.st_mtime;
        s_hosts.clear();
        std::ifstream f("/etc/hosts");
        std::string line;
        while (std::getline(f, line)) {
            auto hash = line.find('#');
            if (hash != std::string::npos) line.resize(hash);
            std::istringstream iss(line);
            std::string ip, tok;
            if (!(iss >> ip)) continue;
            while (iss >> tok) {
                for (char& ch : tok) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                s_hosts.insert(tok);
            }
        }
    }
    return s_hosts.count(host_lower) != 0;
}

// ---- Overlapped WSA I/O tracking (DirtySDK UDP/RAW RX thread) ----
struct PendingWsaOp {
    int fd = -1;
    uint32_t buf_cnt = 0;
    uint32_t iov_len[16]{};
    uint32_t iov_va[16]{};
    uint32_t from_va = 0;
    uint32_t flen_va = 0;
    bool is_from = false;
    uint32_t event_handle = 0;
    bool completed = false;
    uint32_t bytes = 0;
    int wsa_err = 0;
};

std::mutex g_ov_mtx;
std::unordered_map<uint32_t, PendingWsaOp> g_ov_ops;

void set_wsa_event_state(uint32_t ev_handle, bool signaled) {
    if (!ev_handle) return;
    if (auto h = HandleTable::instance().get(ev_handle)) {
        {
            std::lock_guard<std::mutex> lk(h->mtx);
            h->signaled = signaled;
            if (signaled) {
                if (h->manual_reset) h->cv.notify_all();
                else h->cv.notify_one();
            }
        }
        if (signaled) notify_handle_multi_waiters(*h);
    }
}

// Returns: 1 = completed with data, 0 = still EAGAIN/EWOULDBLOCK, -1 = error
int try_complete_recv(PendingWsaOp& op, bool force_nonblock) {
    if (op.fd < 0 || op.buf_cnt == 0) {
        op.completed = true;
        op.bytes = 0;
        op.wsa_err = 10022;
        return -1;
    }
    uint32_t cnt = std::min(op.buf_cnt, 16u);
    struct iovec iov[16]{};
    for (uint32_t i = 0; i < cnt; ++i) {
        iov[i].iov_base = op.iov_va[i] ? (g_mem + op.iov_va[i]) : nullptr;
        iov[i].iov_len  = op.iov_va[i] ? op.iov_len[i] : 0u;
    }
    struct sockaddr_in sin{};
    struct msghdr msg{};
    msg.msg_iov = iov;
    msg.msg_iovlen = static_cast<int>(cnt);
    if (op.is_from && op.from_va) {
        msg.msg_name = &sin;
        msg.msg_namelen = sizeof(sin);
    }
    ssize_t r = ::recvmsg(op.fd, &msg, force_nonblock ? MSG_DONTWAIT : 0);
    if (r >= 0) {
        if (op.is_from && op.from_va) {
            std::memset(g_mem + op.from_va, 0, 16);
            mem_w16(op.from_va + 0, AF_INET);
            std::memcpy(g_mem + op.from_va + 2, &sin.sin_port, 2);
            std::memcpy(g_mem + op.from_va + 4, &sin.sin_addr, 4);
            if (op.flen_va) mem_w32(op.flen_va, 16u);
        }
        op.completed = true;
        op.bytes = static_cast<uint32_t>(r);
        op.wsa_err = 0;
        return 1;
    }
    int e = errno;
    if (e == EAGAIN || e == EWOULDBLOCK) return 0;
    op.completed = true;
    op.bytes = 0;
    op.wsa_err = map_errno_to_wsa(e);
    return -1;
}

// Cache non-zero SO_ERROR consumed by select() so guest getsockopt(SO_ERROR) still observes it
std::mutex g_so_err_mtx;
std::unordered_map<int, int> g_cached_so_error;

struct ThreadHostentBuf {
    uint32_t va = 0;
    uint32_t ensure() {
        if (!va) va = GuestMemory::instance().heap_alloc(128u, true);
        return va;
    }
    ~ThreadHostentBuf() {
        if (va) {
            GuestMemory::instance().heap_free(va);
            va = 0;
        }
    }
};
thread_local ThreadHostentBuf g_tl_hostent;

int translate_wsa_msg_flags(uint32_t wsa_flags) {
    int f = 0;
    if (wsa_flags & 0x1u) f |= MSG_OOB;
    if (wsa_flags & 0x2u) f |= MSG_PEEK;
    return f;
}

uint32_t do_wsa_recv(int fd, uint32_t bufs_va, uint32_t buf_cnt,
                     uint32_t bytes_out_va, uint32_t flags_va,
                     uint32_t from_va, uint32_t flen_va,
                     uint32_t ov_va, bool is_from) {
    if (fd <= 2) {
        g_wsa_last_error = 10038; // WSAENOTSOCK
        return 0xFFFFFFFFu;
    }
    PendingWsaOp op{};
    op.fd = fd;
    op.buf_cnt = bufs_va ? std::min(buf_cnt, 16u) : 0u;
    // Snapshot WSABUF {len, ptr} entries now because DirtySDK allocates the WSABUF array on its local stack!
    for (uint32_t i = 0; i < op.buf_cnt; ++i) {
        op.iov_len[i] = mem_r32(bufs_va + i * 8u + 0u);
        op.iov_va[i]  = mem_r32(bufs_va + i * 8u + 4u);
    }
    op.from_va = from_va;
    op.flen_va = flen_va;
    op.is_from = is_from;
    op.event_handle = ov_va ? mem_r32(ov_va + 16u) : 0u;

    int rc = try_complete_recv(op, ov_va != 0);
    if (rc == 1) {
        if (bytes_out_va) mem_w32(bytes_out_va, op.bytes);
        if (flags_va) mem_w32(flags_va, 0);
        if (ov_va) {
            {
                std::lock_guard<std::mutex> lk(g_ov_mtx);
                g_ov_ops.erase(ov_va);
            }
            set_wsa_event_state(op.event_handle, true);
        }
        return 0u;
    }
    if (rc == 0 && ov_va != 0) {
        set_wsa_event_state(op.event_handle, false);
        {
            std::lock_guard<std::mutex> lk(g_ov_mtx);
            g_ov_ops[ov_va] = op;
        }
        g_wsa_last_error = 997; // WSA_IO_PENDING
        return 0xFFFFFFFFu;
    }
    g_wsa_last_error = (rc == 0) ? 10035 : op.wsa_err;
    return 0xFFFFFFFFu;
}

}  // namespace

void register_winmm_net() {
    // Prevent SIGPIPE from killing the process on broken TCP sockets
    ::signal(SIGPIPE, SIG_IGN);

    auto& d = Dispatch::instance();
    auto mm = [&](const char* n, auto&& h) { d.register_import("WINMM.dll", n, std::forward<decltype(h)>(h)); };
    auto ws = [&](const char* n, auto&& h) { d.register_import("WS2_32.dll", n, std::forward<decltype(h)>(h)); };

    // ---- WINMM Time & Wave ----
    mm("timeGetTime", [](X86Context* c) { ret_stdcall(c, 0, mm_time_ms()); });
    mm("timeBeginPeriod", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("timeEndPeriod", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("timeSetEvent", [](X86Context* c) { ret_stdcall(c, 5, 1); });
    mm("timeKillEvent", [](X86Context* c) { ret_stdcall(c, 1, 0); });

    mm("waveOutGetNumDevs", [](X86Context* c) { ret_stdcall(c, 0, 1); });
    mm("waveOutGetDevCapsA", [](X86Context* c) {
        uint32_t va = stack_arg(c, 1), sz = stack_arg(c, 2);
        if (va && sz >= 52) {
            std::memset(g_mem + va, 0, sz);
            write_guest_cstr(va + 8, 32, "CoreAudio Output");
            mem_w32(va + 40, 0x000FFFFFu); // formats
            mem_w16(va + 44, 2);           // stereo
        }
        ret_stdcall(c, 3, 0);
    });
    mm("waveOutOpen", [](X86Context* c) { ret_stdcall(c, 6, 1); });
    mm("waveOutClose", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("waveOutReset", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("waveOutPrepareHeader", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    mm("waveOutUnprepareHeader", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    mm("waveOutWrite", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    mm("waveOutMessage", [](X86Context* c) {
        uint32_t msg = stack_arg(c, 1), dw1 = stack_arg(c, 2);
        if ((msg == 0x2015u || msg == 0x2017u) && dw1) mem_w32(dw1, 0);
        ret_stdcall(c, 4, 0);
    });

    mm("waveInGetNumDevs", [](X86Context* c) { ret_stdcall(c, 0, 0); });
    mm("waveInGetDevCapsA", [](X86Context* c) {
        uint32_t va = stack_arg(c, 1), sz = stack_arg(c, 2);
        if (va && sz) std::memset(g_mem + va, 0, sz);
        ret_stdcall(c, 3, 2); // MMSYSERR_BADDEVICEID
    });
    mm("waveInOpen", [](X86Context* c) { ret_stdcall(c, 6, 2); });
    mm("waveInClose", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("waveInReset", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("waveInStart", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("waveInStop", [](X86Context* c) { ret_stdcall(c, 1, 0); });
    mm("waveInPrepareHeader", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    mm("waveInUnprepareHeader", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    mm("waveInAddBuffer", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    mm("waveInGetPosition", [](X86Context* c) { ret_stdcall(c, 3, 0); });
    mm("waveInMessage", [](X86Context* c) {
        uint32_t msg = stack_arg(c, 1), dw1 = stack_arg(c, 2);
        if ((msg == 0x2015u || msg == 0x2017u) && dw1) mem_w32(dw1, 0);
        ret_stdcall(c, 4, 0);
    });

    // ---- WS2_32 (POSIX Sockets + Overlapped UDP + Community Server Support) ----
    ws("Ordinal_115", [](X86Context* c) { // WSAStartup
        uint32_t data = stack_arg(c, 1);
        if (data) { std::memset(g_mem + data, 0, 400); mem_w16(data, 0x0202); mem_w16(data + 2, 0x0202); }
        ret_stdcall(c, 2, 0);
    });
    ws("Ordinal_116", [](X86Context* c) { ret_stdcall(c, 0, 0); }); // WSACleanup
    ws("Ordinal_111", [](X86Context* c) { ret_stdcall(c, 0, static_cast<uint32_t>(g_wsa_last_error)); }); // WSAGetLastError
    ws("Ordinal_8", [](X86Context* c) { ret_stdcall(c, 1, htonl(stack_arg(c, 0))); });
    ws("Ordinal_9", [](X86Context* c) { ret_stdcall(c, 1, htons(static_cast<uint16_t>(stack_arg(c, 0)))); });
    ws("Ordinal_14", [](X86Context* c) { ret_stdcall(c, 1, ntohl(stack_arg(c, 0))); });
    ws("Ordinal_15", [](X86Context* c) { ret_stdcall(c, 1, ntohs(static_cast<uint16_t>(stack_arg(c, 0)))); });
    ws("Ordinal_57", [](X86Context* c) { // gethostname
        uint32_t buf = stack_arg(c, 0), len = stack_arg(c, 1);
        char hn[256]{};
        if (::gethostname(hn, sizeof(hn) - 1) != 0 || hn[0] == '\0') {
            std::strcpy(hn, "localhost");
        }
        write_guest_cstr(buf, len, hn);
        ret_stdcall(c, 2, 0);
    });
    ws("Ordinal_23", [](X86Context* c) { // socket
        int fd = ::socket(static_cast<int>(stack_arg(c, 0)), static_cast<int>(stack_arg(c, 1)), static_cast<int>(stack_arg(c, 2)));
        if (fd < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 3, 0xFFFFFFFFu); return; }
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        ret_stdcall(c, 3, static_cast<uint32_t>(fd));
    });
    ws("Ordinal_3", [](X86Context* c) { // closesocket
        int fd = static_cast<int>(stack_arg(c, 0));
        if (fd <= 2) {
            g_wsa_last_error = 10038; // WSAENOTSOCK
            ret_stdcall(c, 1, 0xFFFFFFFFu);
            return;
        }
        std::vector<uint32_t> wake_events;
        {
            std::lock_guard<std::mutex> lk(g_ov_mtx);
            for (auto it = g_ov_ops.begin(); it != g_ov_ops.end(); ) {
                if (it->second.fd == fd) {
                    if (!it->second.completed) {
                        it->second.completed = true;
                        it->second.bytes = 0;
                        it->second.wsa_err = 10004; // WSAEINTR
                        if (it->second.event_handle) wake_events.push_back(it->second.event_handle);
                        ++it;
                    } else {
                        it = g_ov_ops.erase(it);
                    }
                } else {
                    ++it;
                }
            }
        }
        {
            std::lock_guard<std::mutex> slk(g_so_err_mtx);
            g_cached_so_error.erase(fd);
        }
        for (uint32_t ev : wake_events) set_wsa_event_state(ev, true);
        ::close(fd);
        ret_stdcall(c, 1, 0);
    });
    ws("Ordinal_22", [](X86Context* c) { // shutdown
        ::shutdown(static_cast<int>(stack_arg(c, 0)), static_cast<int>(stack_arg(c, 1)));
        ret_stdcall(c, 2, 0);
    });
    ws("Ordinal_10", [](X86Context* c) { // ioctlsocket
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t cmd = stack_arg(c, 1), argp = stack_arg(c, 2);
        if (cmd == 0x8004667Eu && argp) { // FIONBIO
            int flags = fcntl(fd, F_GETFL, 0);
            if (mem_r32(argp)) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            else fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
        } else if (cmd == 0x4004667Fu && argp) { // FIONREAD
            int avail = 0;
            ::ioctl(fd, FIONREAD, &avail);
            mem_w32(argp, static_cast<uint32_t>(std::max(0, avail)));
        }
        ret_stdcall(c, 3, 0);
    });
    // Offline-fast DNS for defunct EA/Massive servers, unless overridden in /etc/hosts
    // (community revival servers) or BP_ALLOW_EA_DNS=1.
    auto net_log_enabled = []() -> bool {
        static int cached = -1;
        if (cached < 0) {
            const char* e = std::getenv("BP_NET_LOG");
            cached = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
        }
        return cached != 0;
    };
    auto net_ms = []() -> uint64_t {
        static uint64_t t0 = 0;
        struct timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = static_cast<uint64_t>(ts.tv_sec) * 1000ULL + static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL;
        if (t0 == 0) t0 = now;
        return now - t0;
    };
    auto is_defunct_ea_host = [](const std::string& host) -> bool {
        if (const char* env = std::getenv("BP_ALLOW_EA_DNS")) {
            if (env[0] != '\0' && env[0] != '0') return false;
        }
        std::string h = host;
        for (char& ch : h) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (is_host_in_etc_hosts(h)) return false;
        return h.find("ea.com") != std::string::npos ||
               h.find("massiveincorporated.com") != std::string::npos ||
               h.find("madserver.net") != std::string::npos ||
               h.find("criteriongames.com") != std::string::npos ||
               h.find("gamespy.com") != std::string::npos;
    };

    ws("Ordinal_52", [is_defunct_ea_host, net_log_enabled, net_ms](X86Context* c) { // gethostbyname (thread-safe via getaddrinfo)
        std::string host = read_guest_cstr(stack_arg(c, 0));
        if (host.empty()) {
            char hn[256]{};
            if (::gethostname(hn, sizeof(hn) - 1) == 0 && hn[0] != '\0') host = hn;
            else host = "localhost";
        }
        if (net_log_enabled()) {
            std::fprintf(stderr, "[NET +%llums] gethostbyname('%s') defunct=%d\n",
                         static_cast<unsigned long long>(net_ms()), host.c_str(), is_defunct_ea_host(host) ? 1 : 0);
        }
        if (is_defunct_ea_host(host)) {
            g_wsa_last_error = 11001; // WSAHOST_NOT_FOUND
            ret_stdcall(c, 1, 0);
            return;
        }
        struct addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        uint32_t ipv4_net = 0;
        bool resolved = false;
        if (::getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res && res->ai_addr) {
            const auto* sin = reinterpret_cast<const struct sockaddr_in*>(res->ai_addr);
            std::memcpy(&ipv4_net, &sin->sin_addr, 4);
            resolved = true;
            ::freeaddrinfo(res);
        } else {
            // Fallback to 127.0.0.1 if resolving our own local hostname fails
            char hn[256]{};
            if ((::gethostname(hn, sizeof(hn) - 1) == 0 && host == hn) || host == "localhost") {
                ipv4_net = htonl(INADDR_LOOPBACK);
                resolved = true;
            }
        }
        if (!resolved) {
            g_wsa_last_error = 11001;
            ret_stdcall(c, 1, 0);
            return;
        }
        // Per-thread guest hostent scratch freed automatically on thread exit
        uint32_t tl_he_va = g_tl_hostent.ensure();
        if (!tl_he_va) { g_wsa_last_error = 10055; ret_stdcall(c, 1, 0); return; }
        std::memset(g_mem + tl_he_va, 0, 128u);
        uint32_t name_va  = tl_he_va + 64u;
        uint32_t addr_va  = tl_he_va + 48u;
        uint32_t list_va  = tl_he_va + 32u;
        uint32_t alias_va = tl_he_va + 24u;
        write_guest_cstr(name_va, 60u, host);
        std::memcpy(g_mem + addr_va, &ipv4_net, 4);
        mem_w32(list_va + 0, addr_va);
        mem_w32(list_va + 4, 0);
        mem_w32(alias_va, 0);
        mem_w32(tl_he_va + 0, name_va);
        mem_w32(tl_he_va + 4, alias_va);
        mem_w16(tl_he_va + 8, AF_INET);
        mem_w16(tl_he_va + 10, 4);
        mem_w32(tl_he_va + 12, list_va);
        ret_stdcall(c, 1, tl_he_va);
    });
    ws("getaddrinfo", [is_defunct_ea_host, net_log_enabled, net_ms](X86Context* c) {
        std::string node = read_guest_cstr(stack_arg(c, 0));
        std::string svc = read_guest_cstr(stack_arg(c, 1));
        uint32_t out_va = stack_arg(c, 3);
        if (out_va) mem_w32(out_va, 0);
        if (net_log_enabled()) {
            std::fprintf(stderr, "[NET +%llums] getaddrinfo('%s', '%s') defunct=%d\n",
                         static_cast<unsigned long long>(net_ms()), node.c_str(), svc.c_str(), is_defunct_ea_host(node) ? 1 : 0);
        }
        if (is_defunct_ea_host(node)) { ret_stdcall(c, 4, 11001); return; }
        struct addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        int rc = ::getaddrinfo(node.empty() ? nullptr : node.c_str(),
                               svc.empty() ? nullptr : svc.c_str(), &hints, &res);
        if (rc != 0 || !res || !res->ai_addr) { ret_stdcall(c, 4, 11001); return; }
        // Allocate 32-byte Win32 addrinfo + 16-byte sockaddr_in
        uint32_t ai_va = GuestMemory::instance().heap_alloc(64u, true);
        if (!ai_va) { ::freeaddrinfo(res); ret_stdcall(c, 4, 8); return; }
        uint32_t sa_va = ai_va + 32u;
        const auto* sin = reinterpret_cast<const struct sockaddr_in*>(res->ai_addr);
        mem_w16(sa_va + 0, AF_INET);
        std::memcpy(g_mem + sa_va + 2, &sin->sin_port, 2);
        std::memcpy(g_mem + sa_va + 4, &sin->sin_addr, 4);
        mem_w32(ai_va + 4, AF_INET);
        mem_w32(ai_va + 8, static_cast<uint32_t>(res->ai_socktype));
        mem_w32(ai_va + 12, static_cast<uint32_t>(res->ai_protocol));
        mem_w32(ai_va + 16, 16u);
        mem_w32(ai_va + 24, sa_va);
        ::freeaddrinfo(res);
        if (out_va) mem_w32(out_va, ai_va);
        ret_stdcall(c, 4, 0);
    });
    ws("freeaddrinfo", [](X86Context* c) {
        uint32_t p = stack_arg(c, 0);
        if (p) GuestMemory::instance().heap_free(p);
        ret_stdcall(c, 1, 0);
    });
    ws("Ordinal_1", [](X86Context* c) { // accept
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t sa_va = stack_arg(c, 1), len_va = stack_arg(c, 2);
        struct sockaddr_in sin{}; socklen_t sl = sizeof(sin);
        int nfd = ::accept(fd, reinterpret_cast<struct sockaddr*>(&sin), &sl);
        if (nfd < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 3, 0xFFFFFFFFu); return; }
        int one = 1;
        ::setsockopt(nfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        if (sa_va) {
            std::memset(g_mem + sa_va, 0, 16);
            mem_w16(sa_va + 0, AF_INET);
            std::memcpy(g_mem + sa_va + 2, &sin.sin_port, 2);
            std::memcpy(g_mem + sa_va + 4, &sin.sin_addr, 4);
        }
        if (len_va) mem_w32(len_va, 16u);
        ret_stdcall(c, 3, static_cast<uint32_t>(nfd));
    });
    ws("Ordinal_2", [](X86Context* c) { // bind
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t sa_va = stack_arg(c, 1);
        struct sockaddr_in sin{};
        sin.sin_len = sizeof(sin);
        sin.sin_family = AF_INET;
        if (sa_va) {
            std::memcpy(&sin.sin_port, g_mem + sa_va + 2, 2);
            std::memcpy(&sin.sin_addr, g_mem + sa_va + 4, 4);
        }
        int r = ::bind(fd, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin));
        if (r < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 3, 0xFFFFFFFFu); return; }
        ret_stdcall(c, 3, 0);
    });
    ws("Ordinal_4", [net_log_enabled, net_ms](X86Context* c) { // connect
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t sa_va = stack_arg(c, 1);
        if (!sa_va) { g_wsa_last_error = 10061; ret_stdcall(c, 3, 0xFFFFFFFFu); return; }
        struct sockaddr_in sin{};
        sin.sin_len = sizeof(sin);
        sin.sin_family = AF_INET;
        std::memcpy(&sin.sin_port, g_mem + sa_va + 2, 2);
        std::memcpy(&sin.sin_addr, g_mem + sa_va + 4, 4);
        if (net_log_enabled()) {
            uint8_t ip[4]; std::memcpy(ip, &sin.sin_addr, 4);
            std::fprintf(stderr, "[NET +%llums] connect(fd=%d, %u.%u.%u.%u:%u)\n",
                         static_cast<unsigned long long>(net_ms()), fd, ip[0], ip[1], ip[2], ip[3], ntohs(sin.sin_port));
        }
        int r = ::connect(fd, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin));
        if (r < 0) {
            int e = errno;
            // Winsock2 returns WSAEWOULDBLOCK (10035) for non-blocking TCP connect()
            g_wsa_last_error = (e == EINPROGRESS) ? 10035 : map_errno_to_wsa(e);
            ret_stdcall(c, 3, 0xFFFFFFFFu);
            return;
        }
        ret_stdcall(c, 3, 0);
    });
    ws("Ordinal_5", [](X86Context* c) { // getpeername
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t sa_va = stack_arg(c, 1), len_va = stack_arg(c, 2);
        struct sockaddr_in sin{}; socklen_t sl = sizeof(sin);
        if (::getpeername(fd, reinterpret_cast<struct sockaddr*>(&sin), &sl) < 0) {
            g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 3, 0xFFFFFFFFu); return;
        }
        if (sa_va) {
            std::memset(g_mem + sa_va, 0, 16);
            mem_w16(sa_va + 0, AF_INET);
            std::memcpy(g_mem + sa_va + 2, &sin.sin_port, 2);
            std::memcpy(g_mem + sa_va + 4, &sin.sin_addr, 4);
        }
        if (len_va) mem_w32(len_va, 16u);
        ret_stdcall(c, 3, 0);
    });
    ws("Ordinal_6", [](X86Context* c) { // getsockname
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t sa_va = stack_arg(c, 1), len_va = stack_arg(c, 2);
        struct sockaddr_in sin{}; socklen_t sl = sizeof(sin);
        if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&sin), &sl) < 0) {
            g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 3, 0xFFFFFFFFu); return;
        }
        if (sa_va) {
            std::memset(g_mem + sa_va, 0, 16);
            mem_w16(sa_va + 0, AF_INET);
            std::memcpy(g_mem + sa_va + 2, &sin.sin_port, 2);
            std::memcpy(g_mem + sa_va + 4, &sin.sin_addr, 4);
        }
        if (len_va) mem_w32(len_va, 16u);
        ret_stdcall(c, 3, 0);
    });
    ws("Ordinal_7", [](X86Context* c) { // getsockopt
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t lvl = stack_arg(c, 1), opt = stack_arg(c, 2);
        uint32_t val_va = stack_arg(c, 3), len_va = stack_arg(c, 4);
        int posix_lvl = -1, posix_opt = -1;
        bool is_so_error = false;
        if (lvl == 0xFFFFu) {
            posix_lvl = SOL_SOCKET;
            switch (opt) {
                case 0x0004u: posix_opt = SO_REUSEADDR; break;
                case 0x0008u: posix_opt = SO_KEEPALIVE; break;
                case 0x0020u: posix_opt = SO_BROADCAST; break;
                case 0x1001u: posix_opt = SO_SNDBUF;    break;
                case 0x1002u: posix_opt = SO_RCVBUF;    break;
                case 0x1007u: posix_opt = SO_ERROR; is_so_error = true; break;
                case 0x1008u: posix_opt = SO_TYPE;      break;
                default: break;
            }
        } else if (lvl == 6u && opt == 1u) {
            posix_lvl = IPPROTO_TCP; posix_opt = TCP_NODELAY;
        } else if (lvl == 0u && opt == 4u) {
            posix_lvl = IPPROTO_IP;  posix_opt = IP_TTL;
        }
        if (posix_lvl < 0 || posix_opt < 0 || !val_va) {
            g_wsa_last_error = 10042; // WSAENOPROTOOPT
            ret_stdcall(c, 5, 0xFFFFFFFFu);
            return;
        }
        int v = 0;
        bool from_cache = false;
        if (is_so_error) {
            std::lock_guard<std::mutex> slk(g_so_err_mtx);
            auto it = g_cached_so_error.find(fd);
            if (it != g_cached_so_error.end()) {
                v = it->second;
                g_cached_so_error.erase(it);
                from_cache = true;
            }
        }
        if (!from_cache) {
            socklen_t sl = sizeof(v);
            if (::getsockopt(fd, posix_lvl, posix_opt, &v, &sl) < 0) {
                g_wsa_last_error = map_errno_to_wsa(errno);
                ret_stdcall(c, 5, 0xFFFFFFFFu);
                return;
            }
        }
        if (is_so_error) v = v ? map_errno_to_wsa(v) : 0;
        uint32_t cap = len_va ? mem_r32(len_va) : 4u;
        if (cap >= 4u) mem_w32(val_va, static_cast<uint32_t>(v));
        else if (cap >= 1u) g_mem[val_va] = static_cast<uint8_t>(v);
        if (len_va) mem_w32(len_va, std::min(cap, 4u));
        ret_stdcall(c, 5, 0);
    });
    ws("Ordinal_21", [](X86Context* c) { // setsockopt
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t lvl = stack_arg(c, 1), opt = stack_arg(c, 2), val_va = stack_arg(c, 3), vlen = stack_arg(c, 4);
        int rc = 0;
        if (val_va && vlen >= 1) {
            int v = (vlen >= 4) ? static_cast<int>(mem_r32(val_va)) : static_cast<int>(g_mem[val_va]);
            if (lvl == 0xFFFFu) {
                switch (opt) {
                    case 0x0004u: rc = ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &v, sizeof(v)); break;
                    case 0x0008u: rc = ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &v, sizeof(v)); break;
                    case 0x0020u: rc = ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &v, sizeof(v)); break;
                    case 0x0080u: if (vlen >= 4) { // SO_LINGER (Win32 uses two u_shorts)
                        struct linger lg{};
                        lg.l_onoff = mem_r16(val_va);
                        lg.l_linger = mem_r16(val_va + 2);
                        rc = ::setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
                    } break;
                    case 0x1001u: rc = ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &v, sizeof(v)); break;
                    case 0x1002u: rc = ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &v, sizeof(v)); break;
                    case 0x1005u: case 0x1006u: { // SO_SNDTIMEO / SO_RCVTIMEO (Win32 DWORD ms -> timeval)
                        struct timeval tv{};
                        tv.tv_sec = v / 1000;
                        tv.tv_usec = (v % 1000) * 1000;
                        rc = ::setsockopt(fd, SOL_SOCKET, (opt == 0x1005u) ? SO_SNDTIMEO : SO_RCVTIMEO, &tv, sizeof(tv));
                        break;
                    }
                    default: break;
                }
            } else if (lvl == 6u && opt == 1u) {
                rc = ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &v, sizeof(v));
            } else if (lvl == 0u && opt == 4u) {
                rc = ::setsockopt(fd, IPPROTO_IP, IP_TTL, &v, sizeof(v));
            }
        }
        if (rc < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 5, 0xFFFFFFFFu); return; }
        ret_stdcall(c, 5, 0);
    });
    ws("Ordinal_16", [](X86Context* c) { // recv
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t buf = stack_arg(c, 1), len = stack_arg(c, 2), flags = stack_arg(c, 3);
        ssize_t r = ::recv(fd, g_mem + buf, len, translate_wsa_msg_flags(flags));
        if (r < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 4, 0xFFFFFFFFu); return; }
        ret_stdcall(c, 4, static_cast<uint32_t>(r));
    });
    ws("Ordinal_17", [](X86Context* c) { // recvfrom
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t buf = stack_arg(c, 1), len = stack_arg(c, 2), flags = stack_arg(c, 3);
        uint32_t from_va = stack_arg(c, 4), flen_va = stack_arg(c, 5);
        struct sockaddr_in sin{}; socklen_t sl = sizeof(sin);
        ssize_t r = ::recvfrom(fd, g_mem + buf, len, translate_wsa_msg_flags(flags),
                               from_va ? reinterpret_cast<struct sockaddr*>(&sin) : nullptr, from_va ? &sl : nullptr);
        if (r < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 6, 0xFFFFFFFFu); return; }
        if (from_va) {
            std::memset(g_mem + from_va, 0, 16);
            mem_w16(from_va + 0, AF_INET);
            std::memcpy(g_mem + from_va + 2, &sin.sin_port, 2);
            std::memcpy(g_mem + from_va + 4, &sin.sin_addr, 4);
        }
        if (flen_va) mem_w32(flen_va, 16u);
        ret_stdcall(c, 6, static_cast<uint32_t>(r));
    });
    ws("Ordinal_19", [](X86Context* c) { // send
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t buf = stack_arg(c, 1), len = stack_arg(c, 2), flags = stack_arg(c, 3);
        ssize_t r = ::send(fd, g_mem + buf, len, (flags & 0x1u) ? MSG_OOB : 0);
        if (r < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 4, 0xFFFFFFFFu); return; }
        ret_stdcall(c, 4, static_cast<uint32_t>(r));
    });
    ws("Ordinal_20", [](X86Context* c) { // sendto
        int fd = static_cast<int>(stack_arg(c, 0));
        uint32_t buf = stack_arg(c, 1), len = stack_arg(c, 2), flags = stack_arg(c, 3), to_va = stack_arg(c, 4);
        struct sockaddr_in sin{};
        sin.sin_len = sizeof(sin);
        sin.sin_family = AF_INET;
        if (to_va) {
            std::memcpy(&sin.sin_port, g_mem + to_va + 2, 2);
            std::memcpy(&sin.sin_addr, g_mem + to_va + 4, 4);
        }
        ssize_t r = ::sendto(fd, g_mem + buf, len, (flags & 0x1u) ? MSG_OOB : 0,
                             to_va ? reinterpret_cast<struct sockaddr*>(&sin) : nullptr, to_va ? sizeof(sin) : 0);
        if (r < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 6, 0xFFFFFFFFu); return; }
        ret_stdcall(c, 6, static_cast<uint32_t>(r));
    });
    ws("Ordinal_18", [](X86Context* c) { // select (implemented via poll() to avoid FD_SETSIZE=1024 cap)
        uint32_t rfds_va = stack_arg(c, 1), wfds_va = stack_arg(c, 2), efds_va = stack_arg(c, 3), tv_va = stack_arg(c, 4);
        struct PollEntry { int fd; short req; };
        std::vector<int> rlist, wlist, elist;
        std::unordered_map<int, size_t> fd_idx;
        std::vector<struct pollfd> pfds;
        auto add_set = [&](uint32_t va, std::vector<int>& out_list, short ev) {
            if (!va) return;
            uint32_t cnt = std::min(mem_r32(va), 64u);
            out_list.reserve(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                int fd = static_cast<int>(mem_r32(va + 4u + i * 4u));
                if (fd < 0) continue;
                out_list.push_back(fd);
                auto [it, inserted] = fd_idx.emplace(fd, pfds.size());
                if (inserted) pfds.push_back(pollfd{fd, ev, 0});
                else pfds[it->second].events |= ev;
            }
        };
        add_set(rfds_va, rlist, POLLIN);
        add_set(wfds_va, wlist, POLLOUT);
        add_set(efds_va, elist, POLLPRI);

        int timeout_ms = -1;
        if (tv_va) {
            uint32_t sec = mem_r32(tv_va), usec = mem_r32(tv_va + 4);
            uint64_t ms64 = static_cast<uint64_t>(sec) * 1000ULL + (usec + 999ULL) / 1000ULL;
            timeout_ms = static_cast<int>(std::min<uint64_t>(ms64, static_cast<uint64_t>(INT32_MAX)));
        }
        if (pfds.empty()) { ret_stdcall(c, 5, 0); return; }
        int pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeout_ms);
        if (pr < 0) { g_wsa_last_error = map_errno_to_wsa(errno); ret_stdcall(c, 5, 0xFFFFFFFFu); return; }

        std::unordered_map<int, uint8_t> out_mask; // bit0=R, bit1=W, bit2=E
        uint32_t total_ready = 0;
        if (pr > 0) {
            for (const auto& p : pfds) {
                uint8_t m = 0;
                if (p.revents & (POLLIN | POLLHUP)) m |= 1u;
                if (p.revents & POLLOUT) m |= 2u;
                if (p.revents & (POLLPRI | POLLERR | POLLNVAL)) m |= 4u;
                // Winsock2 reports failed non-blocking connect() in efds rather than wfds;
                // cache any non-zero SO_ERROR so guest getsockopt(SO_ERROR) still sees it!
                if ((m & 2u) && std::find(elist.begin(), elist.end(), p.fd) != elist.end()) {
                    int so_err = 0;
                    socklen_t sl = sizeof(so_err);
                    if (::getsockopt(p.fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) == 0 && so_err != 0) {
                        {
                            std::lock_guard<std::mutex> slk(g_so_err_mtx);
                            g_cached_so_error[p.fd] = so_err;
                        }
                        m = static_cast<uint8_t>((m & ~2u) | 4u);
                    }
                }
                if (m) out_mask[p.fd] = m;
            }
        }
        auto store_set = [&](uint32_t va, const std::vector<int>& lst, uint8_t bit) {
            if (!va) return;
            uint32_t out_n = 0;
            for (int fd : lst) {
                auto it = out_mask.find(fd);
                if (it != out_mask.end() && (it->second & bit)) {
                    mem_w32(va + 4u + (out_n++) * 4u, static_cast<uint32_t>(fd));
                }
            }
            mem_w32(va, out_n);
            total_ready += out_n;
        };
        store_set(rfds_va, rlist, 1u);
        store_set(wfds_va, wlist, 2u);
        store_set(efds_va, elist, 4u);
        ret_stdcall(c, 5, total_ready);
    });
    ws("WSACreateEvent", [](X86Context* c) {
        auto h = std::make_shared<WinHandle>(); h->kind = HandleKind::Event; h->manual_reset = true;
        ret_stdcall(c, 0, HandleTable::instance().alloc(h));
    });
    ws("WSACloseEvent", [](X86Context* c) { HandleTable::instance().close(stack_arg(c, 0)); ret_stdcall(c, 1, 1); });
    ws("WSASetEvent", [](X86Context* c) {
        set_wsa_event_state(stack_arg(c, 0), true);
        ret_stdcall(c, 1, 1);
    });
    ws("WSAResetEvent", [](X86Context* c) {
        set_wsa_event_state(stack_arg(c, 0), false);
        ret_stdcall(c, 1, 1);
    });
    ws("WSAWaitForMultipleEvents", [](X86Context* c) {
        uint32_t cnt = std::min(stack_arg(c, 0), 64u);
        uint32_t evs_va = stack_arg(c, 1);
        uint32_t timeout_ms = stack_arg(c, 3);
        if (cnt == 0 || !evs_va) {
            ret_stdcall(c, 5, 0x102u); // WSA_WAIT_TIMEOUT
            return;
        }
        std::vector<uint32_t> events(cnt);
        for (uint32_t i = 0; i < cnt; ++i) events[i] = mem_r32(evs_va + i * 4u);

        const bool infinite = (timeout_ms == 0xFFFFFFFFu);
        const auto start = std::chrono::steady_clock::now();

        for (;;) {
            // 1. Check if any WinHandle event is already signaled (e.g. DirtySDK wake/shutdown event)
            for (uint32_t i = 0; i < cnt; ++i) {
                if (auto h = HandleTable::instance().get(events[i])) {
                    std::lock_guard<std::mutex> lk(h->mtx);
                    if (h->signaled) {
                        ret_stdcall(c, 5, i); // WSA_WAIT_EVENT_0 + i
                        return;
                    }
                }
            }

            // 2. Collect pending overlapped sockets bound to any of these event handles
            struct PollItem { uint32_t ov_va; uint32_t ev_idx; int fd; };
            std::vector<PollItem> items;
            {
                std::lock_guard<std::mutex> lk(g_ov_mtx);
                for (auto& [ov_va, op] : g_ov_ops) {
                    if (op.completed || op.fd < 0 || !op.event_handle) continue;
                    for (uint32_t i = 0; i < cnt; ++i) {
                        if (op.event_handle == events[i]) {
                            items.push_back({ov_va, i, op.fd});
                            break;
                        }
                    }
                }
            }

            // Compute remaining wait slice (max 10ms per slice so WSASetEvent wakes promptly, 0% CPU spin)
            int slice_ms = 10;
            if (!infinite) {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count();
                int64_t rem = static_cast<int64_t>(timeout_ms) - elapsed;
                if (rem <= 0) slice_ms = 0;
                else slice_ms = static_cast<int>(std::min<int64_t>(rem, 10));
            }

            if (!items.empty()) {
                std::vector<struct pollfd> pfds(items.size());
                for (size_t i = 0; i < items.size(); ++i) {
                    pfds[i].fd = items[i].fd;
                    pfds[i].events = POLLIN;
                    pfds[i].revents = 0;
                }
                int pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), slice_ms);
                if (pr > 0) {
                    for (size_t i = 0; i < items.size(); ++i) {
                        if (pfds[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
                            uint32_t ev_handle = 0;
                            bool done = false;
                            {
                                std::lock_guard<std::mutex> lk(g_ov_mtx);
                                auto it = g_ov_ops.find(items[i].ov_va);
                                if (it != g_ov_ops.end() && !it->second.completed) {
                                    int r = try_complete_recv(it->second, true);
                                    if (r != 0) {
                                        ev_handle = it->second.event_handle;
                                        done = true;
                                    }
                                }
                            }
                            if (done) {
                                set_wsa_event_state(ev_handle, true);
                                ret_stdcall(c, 5, items[i].ev_idx);
                                return;
                            }
                        }
                    }
                }
            } else if (slice_ms > 0) {
                if (cnt == 1) {
                    if (auto h = HandleTable::instance().get(events[0])) {
                        std::unique_lock<std::mutex> lk(h->mtx);
                        if (!h->signaled) {
                            h->cv.wait_for(lk, std::chrono::milliseconds(slice_ms));
                        }
                    } else {
                        std::unique_lock<std::mutex> lk(HandleTable::instance().wait_mutex());
                        HandleTable::instance().wait_cv().wait_for(lk, std::chrono::milliseconds(slice_ms));
                    }
                } else {
                    std::unique_lock<std::mutex> lk(HandleTable::instance().wait_mutex());
                    std::vector<std::shared_ptr<WinHandle>> hs;
                    hs.reserve(cnt);
                    for (uint32_t i = 0; i < cnt; ++i) {
                        if (auto h = HandleTable::instance().get(events[i])) {
                            h->multi_waiters.fetch_add(1, std::memory_order_seq_cst);
                            hs.push_back(h);
                        }
                    }
                    bool any_sig = false;
                    for (auto& h : hs) {
                        std::lock_guard<std::mutex> hlk(h->mtx);
                        if (h->signaled) { any_sig = true; break; }
                    }
                    if (!any_sig) {
                        HandleTable::instance().wait_cv().wait_for(lk, std::chrono::milliseconds(slice_ms));
                    }
                    for (auto& h : hs) h->multi_waiters.fetch_sub(1, std::memory_order_seq_cst);
                }
            }

            if (!infinite) {
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count();
                if (elapsed >= static_cast<int64_t>(timeout_ms)) {
                    ret_stdcall(c, 5, 0x102u); // WSA_WAIT_TIMEOUT
                    return;
                }
            }
        }
    });
    ws("WSAGetOverlappedResult", [](X86Context* c) {
        uint32_t ov_va = stack_arg(c, 1);
        uint32_t bytes_va = stack_arg(c, 2);
        uint32_t fwait = stack_arg(c, 3);
        uint32_t flags_va = stack_arg(c, 4);
        if (!ov_va) { g_wsa_last_error = 10022; ret_stdcall(c, 5, 0); return; }

        PendingWsaOp copy{};
        bool found = false;
        for (;;) {
            int wait_fd = -1;
            {
                std::lock_guard<std::mutex> lk(g_ov_mtx);
                auto it = g_ov_ops.find(ov_va);
                if (it != g_ov_ops.end()) {
                    found = true;
                    if (!it->second.completed) {
                        // NEVER call blocking recvmsg while holding g_ov_mtx (deadlocks closesocket!)
                        try_complete_recv(it->second, true);
                    }
                    copy = it->second;
                    if (it->second.completed) {
                        g_ov_ops.erase(it);
                        break;
                    }
                    wait_fd = it->second.fd;
                } else {
                    break;
                }
            }
            if (!fwait || wait_fd <= 2) break;
            struct pollfd pfd{wait_fd, POLLIN, 0};
            ::poll(&pfd, 1, 10); // Released g_ov_mtx: closesocket() can cancel cleanly!
        }
        if (!found) { g_wsa_last_error = 10022; ret_stdcall(c, 5, 0); return; }
        if (!copy.completed) { g_wsa_last_error = 996; ret_stdcall(c, 5, 0); return; } // WSA_IO_INCOMPLETE
        if (copy.wsa_err != 0) { g_wsa_last_error = copy.wsa_err; ret_stdcall(c, 5, 0); return; }
        if (bytes_va) mem_w32(bytes_va, copy.bytes);
        if (flags_va) mem_w32(flags_va, 0);
        ret_stdcall(c, 5, 1); // TRUE
    });
    ws("WSAIoctl", [](X86Context* c) { ret_stdcall(c, 9, 0xFFFFFFFFu); });
    ws("WSARecv", [](X86Context* c) {
        uint32_t r = do_wsa_recv(static_cast<int>(stack_arg(c, 0)),
                                 stack_arg(c, 1), stack_arg(c, 2),
                                 stack_arg(c, 3), stack_arg(c, 4),
                                 0u, 0u, stack_arg(c, 5), false);
        ret_stdcall(c, 7, r);
    });
    ws("WSARecvFrom", [](X86Context* c) {
        uint32_t r = do_wsa_recv(static_cast<int>(stack_arg(c, 0)),
                                 stack_arg(c, 1), stack_arg(c, 2),
                                 stack_arg(c, 3), stack_arg(c, 4),
                                 stack_arg(c, 5), stack_arg(c, 6),
                                 stack_arg(c, 7), true);
        ret_stdcall(c, 9, r);
    });
}

}  // namespace bp::win32
