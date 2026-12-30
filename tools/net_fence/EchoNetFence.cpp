// EchoNetFence.dll: TEST-ONLY. Never shipped, never installed outside a staging copy's plugins\.
//
// Loaded by EchoLoader (dbgcore.dll) through DllMain like every plugin. Refuses every outbound
// connection or datagram whose destination is not loopback, inside the game process, and logs each
// refusal with the destination and the calling module. Paths covered: connect, WSAConnect, sendto,
// WSASendTo, WSASendMsg, and the ConnectEx / WSASendMsg extension pointers handed out by WSAIoctl.
// Name lookups (getaddrinfo, GetAddrInfoW, GetAddrInfoExW, gethostbyname) of anything but a local
// name are refused with WSAHOST_NOT_FOUND: the DNS Client service would otherwise send the query.
//
// Log: %ECHOMAPS_ROOT%\EchoNetFence.log, else %TEMP%\EchoNetFence.log (never the game folder).

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>

#include <intrin.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <initializer_list>

#include <MinHook.h>

#pragma intrinsic(_ReturnAddress)

namespace {

HANDLE              g_log = INVALID_HANDLE_VALUE;
CRITICAL_SECTION    g_log_lock;
ULONGLONG           g_attach_ms = 0;
std::atomic<unsigned> g_lines{0};
std::atomic<unsigned> g_refused{0};
constexpr unsigned  kMaxLines = 5000;

void log_line(const char* format, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    const unsigned index = g_lines.fetch_add(1, std::memory_order_relaxed);
    if (index > kMaxLines) return;

    char       text[640];
    SYSTEMTIME now;
    GetLocalTime(&now);
    int n = _snprintf_s(text, sizeof text, _TRUNCATE, "%02u:%02u:%02u.%03u +%llums ", now.wHour, now.wMinute, now.wSecond,
                        now.wMilliseconds, GetTickCount64() - g_attach_ms);
    if (index == kMaxLines) {
        n += _snprintf_s(text + n, sizeof text - n, _TRUNCATE, "line cap %u reached; later events are not logged", kMaxLines);
    } else {
        va_list args;
        va_start(args, format);
        _vsnprintf_s(text + n, sizeof text - n - 2, _TRUNCATE, format, args);
        va_end(args);
        n += static_cast<int>(std::strlen(text + n));
    }
    text[n++] = '\r';
    text[n++] = '\n';
    DWORD written = 0;
    EnterCriticalSection(&g_log_lock);
    WriteFile(g_log, text, static_cast<DWORD>(n), &written, nullptr);
    LeaveCriticalSection(&g_log_lock);
}

void open_log() {
    wchar_t dir[MAX_PATH];
    DWORD   len = GetEnvironmentVariableW(L"ECHOMAPS_ROOT", dir, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) len = GetTempPathW(MAX_PATH, dir);
    if (len == 0 || len >= MAX_PATH - 20) return;
    wchar_t path[MAX_PATH];
    const bool has_slash = dir[len - 1] == L'\\' || dir[len - 1] == L'/';
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s%sEchoNetFence.log", dir, has_slash ? L"" : L"\\");
    g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
}

void describe_caller(const void* address, char* out, size_t cap) {
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(address), &module) ||
        GetModuleFileNameW(module, path, MAX_PATH) == 0) {
        _snprintf_s(out, cap, _TRUNCATE, "%p", address);
        return;
    }
    const wchar_t* base = std::wcsrchr(path, L'\\');
    _snprintf_s(out, cap, _TRUNCATE, "%ls+0x%llx", base != nullptr ? base + 1 : path,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module)));
}

// Writes "ip:port" and returns true when the destination leaves the machine. Loopback and the
// unspecified address stay; a family we do not parse (AF_UNIX and the like) cannot reach a peer.
bool is_remote(const sockaddr* addr, int len, char* out, size_t cap) {
    if (addr == nullptr) {
        _snprintf_s(out, cap, _TRUNCATE, "(no address)");
        return false;
    }
    char ip[INET6_ADDRSTRLEN] = {};
    if (addr->sa_family == AF_INET && len >= static_cast<int>(sizeof(sockaddr_in))) {
        const auto* v4 = reinterpret_cast<const sockaddr_in*>(addr);
        inet_ntop(AF_INET, &v4->sin_addr, ip, sizeof ip);
        _snprintf_s(out, cap, _TRUNCATE, "%s:%u", ip, ntohs(v4->sin_port));
        const uint32_t host = ntohl(v4->sin_addr.s_addr);
        return (host >> 24) != 127u && host != INADDR_ANY;
    }
    if (addr->sa_family == AF_INET6 && len >= static_cast<int>(sizeof(sockaddr_in6))) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6*>(addr);
        inet_ntop(AF_INET6, &v6->sin6_addr, ip, sizeof ip);
        _snprintf_s(out, cap, _TRUNCATE, "[%s]:%u", ip, ntohs(v6->sin6_port));
        if (IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr) || IN6_IS_ADDR_UNSPECIFIED(&v6->sin6_addr)) return false;
        if (IN6_IS_ADDR_V4MAPPED(&v6->sin6_addr)) {
            const uint8_t* b = v6->sin6_addr.s6_addr;
            const bool zero = b[12] == 0 && b[13] == 0 && b[14] == 0 && b[15] == 0;
            return b[12] != 127 && !zero;
        }
        return true;
    }
    _snprintf_s(out, cap, _TRUNCATE, "family=%d", static_cast<int>(addr->sa_family));
    return false;
}

// True = refuse. Every refusal is logged; allowed connects are logged too (they are few and show
// what the game reached locally), allowed datagrams are not (a local session sends them per frame).
bool refuse(const sockaddr* to, int len, const char* via, const void* caller, bool log_allowed) {
    char dest[80];
    const bool remote = is_remote(to, len, dest, sizeof dest);
    if (!remote && !log_allowed) return false;
    char module[200];
    describe_caller(caller, module, sizeof module);
    if (remote) {
        const unsigned count = g_refused.fetch_add(1, std::memory_order_relaxed) + 1;
        log_line("REFUSED %s %s caller=%s (refusal #%u)", via, dest, module, count);
    } else {
        log_line("allowed %s %s caller=%s", via, dest, module);
    }
    return remote;
}

using ConnectFn       = int(WSAAPI*)(SOCKET, const sockaddr*, int);
using WsaConnectFn    = int(WSAAPI*)(SOCKET, const sockaddr*, int, LPWSABUF, LPWSABUF, LPQOS, LPQOS);
using SendToFn        = int(WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
using WsaSendToFn     = int(WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int, LPWSAOVERLAPPED,
                                     LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WsaSendMsgFn    = int(WSAAPI*)(SOCKET, LPWSAMSG, DWORD, LPDWORD, LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using WsaIoctlFn      = int(WSAAPI*)(SOCKET, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPWSAOVERLAPPED,
                                     LPWSAOVERLAPPED_COMPLETION_ROUTINE);
using GetAddrInfoAFn  = INT(WSAAPI*)(PCSTR, PCSTR, const ADDRINFOA*, PADDRINFOA*);
using GetAddrInfoWFn  = INT(WSAAPI*)(PCWSTR, PCWSTR, const ADDRINFOW*, PADDRINFOW*);
using GetAddrInfoExWFn = INT(WSAAPI*)(PCWSTR, PCWSTR, DWORD, LPGUID, const ADDRINFOEXW*, PADDRINFOEXW*, timeval*, LPOVERLAPPED,
                                      LPLOOKUPSERVICE_COMPLETION_ROUTINE, LPHANDLE);
using GetHostByNameFn = hostent*(WSAAPI*)(const char*);

ConnectFn        real_connect;
WsaConnectFn     real_wsa_connect;
SendToFn         real_sendto;
WsaSendToFn      real_wsa_sendto;
WsaSendMsgFn     real_wsa_sendmsg;
WsaIoctlFn       real_wsa_ioctl;
GetAddrInfoAFn   real_getaddrinfo;
GetAddrInfoWFn   real_getaddrinfo_w;
GetAddrInfoExWFn real_getaddrinfo_ex_w;
GetHostByNameFn  real_gethostbyname;

const GUID kConnectExId  = WSAID_CONNECTEX;
const GUID kWsaSendMsgId = WSAID_WSASENDMSG;

void* extension_for(SOCKET s, const GUID& id) {
    GUID  want  = id;
    void* fn    = nullptr;
    DWORD bytes = 0;
    if (real_wsa_ioctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &want, sizeof want, &fn, sizeof fn, &bytes, nullptr, nullptr) != 0) {
        return nullptr;
    }
    return fn;
}

int WSAAPI fence_connect(SOCKET s, const sockaddr* name, int len) {
    if (refuse(name, len, "connect", _ReturnAddress(), true)) {
        WSASetLastError(WSAECONNREFUSED);
        return SOCKET_ERROR;
    }
    return real_connect(s, name, len);
}

int WSAAPI fence_wsa_connect(SOCKET s, const sockaddr* name, int len, LPWSABUF caller_data, LPWSABUF callee_data, LPQOS sqos,
                             LPQOS gqos) {
    if (refuse(name, len, "WSAConnect", _ReturnAddress(), true)) {
        WSASetLastError(WSAECONNREFUSED);
        return SOCKET_ERROR;
    }
    return real_wsa_connect(s, name, len, caller_data, callee_data, sqos, gqos);
}

// The real ConnectEx is looked up again per call: each provider hands out its own pointer, and
// a socket's provider is only known from the socket.
BOOL PASCAL fence_connect_ex(SOCKET s, const sockaddr* name, int len, PVOID send, DWORD send_len, LPDWORD sent, LPOVERLAPPED ov) {
    if (refuse(name, len, "ConnectEx", _ReturnAddress(), true)) {
        WSASetLastError(WSAECONNREFUSED);
        return FALSE;
    }
    const auto real = reinterpret_cast<LPFN_CONNECTEX>(extension_for(s, kConnectExId));
    if (real == nullptr) return FALSE;
    return real(s, name, len, send, send_len, sent, ov);
}

int WSAAPI fence_sendto(SOCKET s, const char* buf, int len, int flags, const sockaddr* to, int to_len) {
    if (refuse(to, to_len, "sendto", _ReturnAddress(), false)) {
        WSASetLastError(WSAENETUNREACH);
        return SOCKET_ERROR;
    }
    return real_sendto(s, buf, len, flags, to, to_len);
}

int WSAAPI fence_wsa_sendto(SOCKET s, LPWSABUF bufs, DWORD count, LPDWORD sent, DWORD flags, const sockaddr* to, int to_len,
                            LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    if (refuse(to, to_len, "WSASendTo", _ReturnAddress(), false)) {
        WSASetLastError(WSAENETUNREACH);
        return SOCKET_ERROR;
    }
    return real_wsa_sendto(s, bufs, count, sent, flags, to, to_len, ov, done);
}

bool refuse_msg(const WSAMSG* msg, const char* via, const void* caller) {
    return msg != nullptr && refuse(msg->name, msg->namelen, via, caller, false);
}

int WSAAPI fence_wsa_sendmsg(SOCKET s, LPWSAMSG msg, DWORD flags, LPDWORD sent, LPWSAOVERLAPPED ov,
                             LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    if (refuse_msg(msg, "WSASendMsg", _ReturnAddress())) {
        WSASetLastError(WSAENETUNREACH);
        return SOCKET_ERROR;
    }
    return real_wsa_sendmsg(s, msg, flags, sent, ov, done);
}

int WSAAPI fence_wsa_sendmsg_ext(SOCKET s, LPWSAMSG msg, DWORD flags, LPDWORD sent, LPWSAOVERLAPPED ov,
                                 LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    if (refuse_msg(msg, "WSASendMsg(ext)", _ReturnAddress())) {
        WSASetLastError(WSAENETUNREACH);
        return SOCKET_ERROR;
    }
    const auto real = reinterpret_cast<LPFN_WSASENDMSG>(extension_for(s, kWsaSendMsgId));
    if (real == nullptr) return SOCKET_ERROR;
    return real(s, msg, flags, sent, ov, done);
}

int WSAAPI fence_wsa_ioctl(SOCKET s, DWORD code, LPVOID in, DWORD in_len, LPVOID out, DWORD out_len, LPDWORD returned,
                           LPWSAOVERLAPPED ov, LPWSAOVERLAPPED_COMPLETION_ROUTINE done) {
    const int rc = real_wsa_ioctl(s, code, in, in_len, out, out_len, returned, ov, done);
    if (rc != 0 || code != SIO_GET_EXTENSION_FUNCTION_POINTER || in == nullptr || in_len < sizeof(GUID) || out == nullptr ||
        out_len < sizeof(void*)) {
        return rc;
    }
    const GUID& want = *static_cast<const GUID*>(in);
    if (IsEqualGUID(want, kConnectExId)) {
        *static_cast<void**>(out) = reinterpret_cast<void*>(&fence_connect_ex);
    } else if (IsEqualGUID(want, kWsaSendMsgId)) {
        *static_cast<void**>(out) = reinterpret_cast<void*>(&fence_wsa_sendmsg_ext);
    }
    return rc;
}

char g_host_dns[256];
char g_host_fqdn[256];
char g_host_netbios[MAX_COMPUTERNAME_LENGTH + 1];

void read_own_names() {
    DWORD size = sizeof g_host_dns;
    if (!GetComputerNameExA(ComputerNameDnsHostname, g_host_dns, &size)) g_host_dns[0] = '\0';
    size = sizeof g_host_fqdn;
    if (!GetComputerNameExA(ComputerNameDnsFullyQualified, g_host_fqdn, &size)) g_host_fqdn[0] = '\0';
    size = sizeof g_host_netbios;
    if (!GetComputerNameExA(ComputerNameNetBIOS, g_host_netbios, &size)) g_host_netbios[0] = '\0';
}

// A name is local when resolving it needs no DNS server: none at all (the passive/bind form),
// localhost, an IP literal, or this machine's own name.
bool is_local_name(const char* name) {
    if (name == nullptr || name[0] == '\0' || _stricmp(name, "localhost") == 0) return true;
    in6_addr literal{};
    if (inet_pton(AF_INET, name, &literal) == 1 || inet_pton(AF_INET6, name, &literal) == 1) return true;
    for (const char* own : {g_host_dns, g_host_fqdn, g_host_netbios}) {
        if (own[0] != '\0' && _stricmp(name, own) == 0) return true;
    }
    return false;
}

// True = refuse. Every lookup is logged, refused or not.
bool refuse_lookup(const char* via, const char* name, const void* caller) {
    char module[200];
    describe_caller(caller, module, sizeof module);
    const bool local = is_local_name(name);
    log_line("%s %s \"%s\" caller=%s", local ? "lookup" : "REFUSED lookup", via, name != nullptr ? name : "(null)", module);
    if (!local) g_refused.fetch_add(1, std::memory_order_relaxed);
    return !local;
}

bool refuse_lookup_w(const char* via, const wchar_t* name, const void* caller) {
    if (name == nullptr) return refuse_lookup(via, nullptr, caller);
    char narrow[256];
    if (WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof narrow, nullptr, nullptr) == 0) {
        strcpy_s(narrow, "(unconvertible name)");
    }
    return refuse_lookup(via, narrow, caller);
}

INT WSAAPI fence_getaddrinfo(PCSTR name, PCSTR service, const ADDRINFOA* hints, PADDRINFOA* result) {
    if (refuse_lookup("getaddrinfo", name, _ReturnAddress())) {
        WSASetLastError(WSAHOST_NOT_FOUND);
        return WSAHOST_NOT_FOUND;
    }
    return real_getaddrinfo(name, service, hints, result);
}

INT WSAAPI fence_getaddrinfo_w(PCWSTR name, PCWSTR service, const ADDRINFOW* hints, PADDRINFOW* result) {
    if (refuse_lookup_w("GetAddrInfoW", name, _ReturnAddress())) {
        WSASetLastError(WSAHOST_NOT_FOUND);
        return WSAHOST_NOT_FOUND;
    }
    return real_getaddrinfo_w(name, service, hints, result);
}

// A synchronous error return is a valid completion even when the caller asked for overlapped.
INT WSAAPI fence_getaddrinfo_ex_w(PCWSTR name, PCWSTR service, DWORD space, LPGUID provider, const ADDRINFOEXW* hints,
                                  PADDRINFOEXW* result, timeval* timeout, LPOVERLAPPED ov, LPLOOKUPSERVICE_COMPLETION_ROUTINE done,
                                  LPHANDLE cancel) {
    if (refuse_lookup_w("GetAddrInfoExW", name, _ReturnAddress())) {
        WSASetLastError(WSAHOST_NOT_FOUND);
        return WSAHOST_NOT_FOUND;
    }
    return real_getaddrinfo_ex_w(name, service, space, provider, hints, result, timeout, ov, done, cancel);
}

hostent* WSAAPI fence_gethostbyname(const char* name) {
    if (refuse_lookup("gethostbyname", name, _ReturnAddress())) {
        WSASetLastError(WSAHOST_NOT_FOUND);
        return nullptr;
    }
    return real_gethostbyname(name);
}

struct HookRow {
    const char* name;
    void*       detour;
    void**      original;
};

// MH_ApplyQueued suspends every other thread, which must not happen under the loader lock, so
// arming runs here. The game opens no socket until long after its plugins have loaded; the log
// line's timestamp against the game log's first network line is the measurement of that margin.
DWORD WINAPI arm(void*) {
    const HookRow rows[] = {
        {"connect", reinterpret_cast<void*>(&fence_connect), reinterpret_cast<void**>(&real_connect)},
        {"WSAConnect", reinterpret_cast<void*>(&fence_wsa_connect), reinterpret_cast<void**>(&real_wsa_connect)},
        {"sendto", reinterpret_cast<void*>(&fence_sendto), reinterpret_cast<void**>(&real_sendto)},
        {"WSASendTo", reinterpret_cast<void*>(&fence_wsa_sendto), reinterpret_cast<void**>(&real_wsa_sendto)},
        {"WSASendMsg", reinterpret_cast<void*>(&fence_wsa_sendmsg), reinterpret_cast<void**>(&real_wsa_sendmsg)},
        {"WSAIoctl", reinterpret_cast<void*>(&fence_wsa_ioctl), reinterpret_cast<void**>(&real_wsa_ioctl)},
        {"getaddrinfo", reinterpret_cast<void*>(&fence_getaddrinfo), reinterpret_cast<void**>(&real_getaddrinfo)},
        {"GetAddrInfoW", reinterpret_cast<void*>(&fence_getaddrinfo_w), reinterpret_cast<void**>(&real_getaddrinfo_w)},
        {"GetAddrInfoExW", reinterpret_cast<void*>(&fence_getaddrinfo_ex_w), reinterpret_cast<void**>(&real_getaddrinfo_ex_w)},
        {"gethostbyname", reinterpret_cast<void*>(&fence_gethostbyname), reinterpret_cast<void**>(&real_gethostbyname)},
    };
    constexpr unsigned kRowCount = sizeof rows / sizeof rows[0];

    read_own_names();
    HMODULE ws2 = LoadLibraryW(L"ws2_32.dll");
    if (ws2 == nullptr) {
        log_line("FAILED: ws2_32.dll did not load (error %lu); NOTHING is fenced", GetLastError());
        return 1;
    }
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK) {
        log_line("FAILED: MH_Initialize returned %s; NOTHING is fenced", MH_StatusToString(init));
        return 1;
    }
    unsigned queued = 0;
    for (const HookRow& row : rows) {
        void* target = reinterpret_cast<void*>(GetProcAddress(ws2, row.name));
        if (target == nullptr) {
            log_line("FAILED: %s not exported by ws2_32.dll", row.name);
            continue;
        }
        const MH_STATUS created = MH_CreateHook(target, row.detour, row.original);
        const MH_STATUS enabled = created == MH_OK ? MH_QueueEnableHook(target) : created;
        if (enabled != MH_OK) {
            log_line("FAILED: hook %s: %s", row.name, MH_StatusToString(enabled));
            continue;
        }
        ++queued;
    }
    const MH_STATUS applied = MH_ApplyQueued();
    if (applied != MH_OK) {
        log_line("FAILED: MH_ApplyQueued returned %s; NOTHING is fenced", MH_StatusToString(applied));
        return 1;
    }
    log_line("%s: %u of %u ws2_32 hooks live", queued == kRowCount ? "armed" : "PARTIAL", queued, kRowCount);
    return 0;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(self);
    InitializeCriticalSection(&g_log_lock);
    g_attach_ms = GetTickCount64();
    open_log();
    log_line("EchoNetFence attached pid=%lu (test-only): refuses non-loopback connect/ConnectEx/sendto/WSASendTo/WSASendMsg and non-local name lookups",
             GetCurrentProcessId());
    HANDLE worker = CreateThread(nullptr, 0, arm, nullptr, 0, nullptr);
    if (worker == nullptr) {
        log_line("FAILED: the arming thread did not start (error %lu); NOTHING is fenced", GetLastError());
    } else {
        CloseHandle(worker);
    }
    return TRUE;
}
