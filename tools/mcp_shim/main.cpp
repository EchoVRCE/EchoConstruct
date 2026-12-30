// echoconstruct-mcp: the stdio shim an MCP client launches (MCP_DESIGN 15.1). It finds the running editor through
// the per-user runtime file the editor writes while Settings > Agents is on, so the client is configured once and
// keeps working across new tokens and port fallbacks. It prints nothing of its own except argument errors.

#include <fcntl.h>
#include <io.h>

#include <cstdio>
#include <iostream>
#include <string_view>

#include <echo/foundation/app_data.hpp>
#include <echo/mcp/client.hpp>
#include <echo/mcp/platform.hpp>

int wmain(int argc, wchar_t** argv) {
    using namespace echo::mcp;
    // JSON-RPC lines end in \n alone; text mode would add \r.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);

    ShimOptions options;
    if (const std::filesystem::path root = echo::app_data_root(); !root.empty()) options.runtime_file = root / L"mcp.json";
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg = argv[i];
        if (arg == L"--runtime-file" && i + 1 < argc) {
            options.runtime_file = argv[++i];
        } else {
            std::fwprintf(stderr, L"usage: echoconstruct-mcp [--runtime-file <path>]\nunknown argument: %ls\n", argv[i]);
            return 2;
        }
    }
    options.connect       = [](echo::u16 port, const std::string& token) { return make_http_transport(port, token); };
    options.process_alive = process_alive;
    return run_stdio_shim(std::cin, std::cout, options);
}
