// script_check.exe: the export host check (I8). Shipped beside the editor and run by
// script_host_check as a child process, so a fault in a graph DLL ends this process, not the editor.
//   script_check <search-root> <dll> <class>...
//   script_check --version
// The catalogue is script/catalog (an installed editor) or tools/script-harness/catalog (the source tree), at or
// above <search-root>.

#include "host_load.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {
        std::printf("script_check %s\n", ECHO_VERSION);
        return 0;
    }
    // A graph of flow intrinsics and inlined writes binds no class; its module must still load.
    if (argc < 3) {
        std::printf("usage: script_check <search-root> <dll> [NodeClass|ExpressionClass]...\n");
        return 2;
    }
    std::string catalog;
    for (fs::path dir = argv[1]; !dir.empty(); dir = dir.parent_path()) {
        for (const fs::path& kept : {dir / "script" / "catalog", dir / "tools" / "script-harness" / "catalog"}) {
            if (catalog.empty() && fs::exists(kept / "SCRIPT_TYPE_CATALOG.tsv")) catalog = kept.string();
        }
        if (!catalog.empty() || dir == dir.parent_path()) break;
    }
    if (catalog.empty()) {
        std::printf("usage: script_check found no script/catalog at or above %s\n", argv[1]);
        return 2;
    }
    std::vector<char*> args{argv[0], catalog.data()};
    for (int i = 2; i < argc; ++i) args.push_back(argv[i]);
    return run_host_load(static_cast<int>(args.size()), args.data());
}
