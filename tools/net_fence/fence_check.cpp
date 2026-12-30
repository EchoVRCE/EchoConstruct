// fence_check <EchoNetFence.dll> <scratch dir>: loads the fence into this process and proves each
// covered path refuses a non-loopback destination and passes a loopback one. The remote cases run
// only after the fence reports "armed", so a broken fence never sends a packet from this check.
// Remote addresses are documentation ranges (192.0.2.0/24, 2001:db8::/32).

#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <windows.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int g_failed = 0;

void check(bool ok, const char* what) {
    std::printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

std::string read_file(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

sockaddr_in v4(const char* ip, u_short port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    inet_pton(AF_INET, ip, &a.sin_addr);
    return a;
}

sockaddr_in6 v6(const char* ip, u_short port) {
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(port);
    inet_pton(AF_INET6, ip, &a.sin6_addr);
    return a;
}

template <class Addr>
bool refused_connect(int family, const Addr& to, int expected) {
    SOCKET s = socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (family == AF_INET6) {
        DWORD off = 0;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof off);
    }
    const int rc = connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof to);
    const int err = WSAGetLastError();
    closesocket(s);
    return rc == SOCKET_ERROR && err == expected;
}

LPFN_CONNECTEX connect_ex_for(SOCKET s) {
    GUID id = WSAID_CONNECTEX;
    LPFN_CONNECTEX fn = nullptr;
    DWORD bytes = 0;
    WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof id, &fn, sizeof fn, &bytes, nullptr, nullptr);
    return fn;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) {
        std::printf("usage: fence_check <EchoNetFence.dll> <scratch dir>\n");
        return 2;
    }
    const std::wstring log_path = std::wstring(argv[2]) + L"\\EchoNetFence.log";
    SetEnvironmentVariableW(L"ECHOMAPS_ROOT", argv[2]);
    DeleteFileW(log_path.c_str());

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    if (LoadLibraryW(argv[1]) == nullptr) {
        std::printf("FAIL: LoadLibrary error %lu\n", GetLastError());
        return 1;
    }
    bool armed = false;
    for (int i = 0; i < 100 && !armed; ++i) {
        Sleep(50);
        armed = read_file(log_path).find("armed: 10 of 10") != std::string::npos;
    }
    check(armed, "the fence logs 'armed: 10 of 10' within 5 s of attach");
    if (!armed) {
        std::printf("%s\nnot armed: remote cases skipped so nothing leaves the machine\n", read_file(log_path).c_str());
        return 1;
    }

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in local = v4("127.0.0.1", 0);
    bind(listener, reinterpret_cast<sockaddr*>(&local), sizeof local);
    listen(listener, 4);
    int local_len = sizeof local;
    getsockname(listener, reinterpret_cast<sockaddr*>(&local), &local_len);

    {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        check(connect(s, reinterpret_cast<sockaddr*>(&local), sizeof local) == 0, "connect to a 127.0.0.1 listener succeeds");
        closesocket(s);
    }
    check(refused_connect(AF_INET, v4("192.0.2.1", 443), WSAECONNREFUSED), "connect 192.0.2.1:443 -> WSAECONNREFUSED");
    check(refused_connect(AF_INET6, v6("2001:db8::1", 443), WSAECONNREFUSED), "connect [2001:db8::1]:443 -> WSAECONNREFUSED");
    check(refused_connect(AF_INET6, v6("::ffff:192.0.2.1", 443), WSAECONNREFUSED), "connect v4-mapped 192.0.2.1 -> WSAECONNREFUSED");
    {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        const sockaddr_in to = v4("192.0.2.1", 80);
        const int rc = WSAConnect(s, reinterpret_cast<const sockaddr*>(&to), sizeof to, nullptr, nullptr, nullptr, nullptr);
        check(rc == SOCKET_ERROR && WSAGetLastError() == WSAECONNREFUSED, "WSAConnect 192.0.2.1:80 -> WSAECONNREFUSED");
        closesocket(s);
    }
    {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in any = v4("0.0.0.0", 0);
        bind(s, reinterpret_cast<sockaddr*>(&any), sizeof any);
        const LPFN_CONNECTEX connect_ex = connect_ex_for(s);
        const sockaddr_in to = v4("192.0.2.1", 443);
        OVERLAPPED ov{};
        const BOOL ok = connect_ex != nullptr && connect_ex(s, reinterpret_cast<const sockaddr*>(&to), sizeof to, nullptr, 0, nullptr, &ov);
        check(connect_ex != nullptr && !ok && WSAGetLastError() == WSAECONNREFUSED, "ConnectEx 192.0.2.1:443 -> WSAECONNREFUSED");
        closesocket(s);
    }
    {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in any = v4("127.0.0.1", 0);
        bind(s, reinterpret_cast<sockaddr*>(&any), sizeof any);
        const LPFN_CONNECTEX connect_ex = connect_ex_for(s);
        OVERLAPPED ov{};
        ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        BOOL ok = connect_ex(s, reinterpret_cast<const sockaddr*>(&local), sizeof local, nullptr, 0, nullptr, &ov);
        DWORD bytes = 0, flags = 0;
        if (!ok && WSAGetLastError() == WSA_IO_PENDING) ok = WSAGetOverlappedResult(s, &ov, &bytes, TRUE, &flags);
        check(ok == TRUE, "ConnectEx to the 127.0.0.1 listener succeeds through the fence's forwarder");
        CloseHandle(ov.hEvent);
        closesocket(s);
    }

    SOCKET udp_in = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in udp_local = v4("127.0.0.1", 0);
    bind(udp_in, reinterpret_cast<sockaddr*>(&udp_local), sizeof udp_local);
    int udp_len = sizeof udp_local;
    getsockname(udp_in, reinterpret_cast<sockaddr*>(&udp_local), &udp_len);
    {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        const sockaddr_in remote = v4("192.0.2.1", 9);
        check(sendto(s, "x", 1, 0, reinterpret_cast<const sockaddr*>(&udp_local), sizeof udp_local) == 1, "sendto 127.0.0.1 passes");
        const int rc = sendto(s, "x", 1, 0, reinterpret_cast<const sockaddr*>(&remote), sizeof remote);
        check(rc == SOCKET_ERROR && WSAGetLastError() == WSAENETUNREACH, "sendto 192.0.2.1:9 -> WSAENETUNREACH");

        char byte = 'y';
        WSABUF buf{1, &byte};
        DWORD sent = 0;
        const int rc2 = WSASendTo(s, &buf, 1, &sent, 0, reinterpret_cast<const sockaddr*>(&remote), sizeof remote, nullptr, nullptr);
        check(rc2 == SOCKET_ERROR && WSAGetLastError() == WSAENETUNREACH, "WSASendTo 192.0.2.1:9 -> WSAENETUNREACH");

        WSAMSG msg{};
        msg.name = const_cast<sockaddr*>(reinterpret_cast<const sockaddr*>(&remote));
        msg.namelen = sizeof remote;
        msg.lpBuffers = &buf;
        msg.dwBufferCount = 1;
        const int rc3 = WSASendMsg(s, &msg, 0, &sent, nullptr, nullptr);
        check(rc3 == SOCKET_ERROR && WSAGetLastError() == WSAENETUNREACH, "WSASendMsg 192.0.2.1:9 -> WSAENETUNREACH");
        msg.name = reinterpret_cast<sockaddr*>(&udp_local);
        msg.namelen = sizeof udp_local;
        check(WSASendMsg(s, &msg, 0, &sent, nullptr, nullptr) == 0 && sent == 1, "WSASendMsg 127.0.0.1 passes");
        closesocket(s);
    }

    addrinfo* result = nullptr;
    check(getaddrinfo("localhost", "80", nullptr, &result) == 0, "getaddrinfo(localhost) resolves");
    if (result != nullptr) freeaddrinfo(result);
    result = nullptr;
    check(getaddrinfo("127.0.0.1", "80", nullptr, &result) == 0, "getaddrinfo of an IP literal resolves");
    if (result != nullptr) freeaddrinfo(result);
    result = nullptr;
    check(getaddrinfo("example.invalid", "80", nullptr, &result) == WSAHOST_NOT_FOUND && result == nullptr,
          "getaddrinfo(example.invalid) -> WSAHOST_NOT_FOUND without a query");
    ADDRINFOW* wide = nullptr;
    check(GetAddrInfoW(L"example.invalid", L"80", nullptr, &wide) == WSAHOST_NOT_FOUND, "GetAddrInfoW(example.invalid) refused");
    check(gethostbyname("example.invalid") == nullptr && WSAGetLastError() == WSAHOST_NOT_FOUND, "gethostbyname(example.invalid) refused");
    char own[256] = {};
    DWORD own_size = sizeof own;
    GetComputerNameExA(ComputerNameDnsHostname, own, &own_size);
    result = nullptr;
    check(getaddrinfo(own, "80", nullptr, &result) == 0, "getaddrinfo of this machine's own name resolves");
    if (result != nullptr) freeaddrinfo(result);

    const std::string log = read_file(log_path);
    check(log.find("REFUSED connect 192.0.2.1:443 caller=fence_check.exe+") != std::string::npos,
          "the log names the destination and the calling module");
    check(log.find("REFUSED ConnectEx 192.0.2.1:443") != std::string::npos, "ConnectEx refusal logged");
    check(log.find("REFUSED WSASendMsg 192.0.2.1:9") != std::string::npos, "WSASendMsg refusal logged");
    check(log.find("allowed connect 127.0.0.1:") != std::string::npos, "loopback connects are logged as allowed");
    check(log.find("lookup getaddrinfo \"localhost\"") != std::string::npos, "name lookups are logged");
    check(log.find("REFUSED lookup getaddrinfo \"example.invalid\" caller=fence_check.exe+") != std::string::npos,
          "a refused lookup is logged with its caller");
    check(log.find("REFUSED lookup getaddrinfo \"localhost\"") == std::string::npos, "localhost is never refused");
    check(log.find("REFUSED sendto 127.0.0.1") == std::string::npos, "no loopback destination was refused");

    std::printf("--- EchoNetFence.log ---\n%s", log.c_str());
    std::printf("%s (%d failed)\n", g_failed == 0 ? "FENCE CHECK PASS" : "FENCE CHECK FAIL", g_failed);
    return g_failed == 0 ? 0 : 1;
}
