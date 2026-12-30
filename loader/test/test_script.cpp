// The harmless foreign script DLL of the map loader's host test: running it leaves one mark in the process.
#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) SetEnvironmentVariableW(L"EMK2_TEST_SCRIPT_RAN", L"1");
    return TRUE;
}

extern "C" __declspec(dllexport) void setup_bindings() {}
