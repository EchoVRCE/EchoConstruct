// A stand-in for script_check in script_dll_cache_tests' host-check must-fails. run_script_check passes the
// checker's own folder first; that folder's name picks the fault.
#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <string>

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const std::string mode = std::filesystem::path(argv[1]).filename().string();
    const std::string dll = std::filesystem::path(argv[2]).filename().string();
    if (mode == "crash") {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        volatile int* nowhere = nullptr;
        *nowhere = 1;
    }
    if (mode == "hang") Sleep(INFINITE);
    if (mode == "other_dll") std::printf("HOST-LOAD other.dll: PASS (0 failed)\n");
    if (mode == "pass") std::printf("HOST-LOAD %s: PASS (0 failed)\n", dll.c_str());
    return 0;
}
