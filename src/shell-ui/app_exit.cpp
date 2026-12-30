#include <ui/app_exit.hpp>

#include <cstdio>
#include <cstdlib>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#ifndef _DLL
#error "join_jobs_before_exit redirects the program's imported exit(); it needs the DLL CRT (/MD)"
#endif

namespace echo::ui {
namespace {

using ExitFunction = void(__cdecl*)(int);
ExitFunction g_crt_exit = nullptr;

// The CRT's exit() runs static destructors and atexit functions under its exit lock. A job still running then reads
// statics that are already gone, or blocks on that lock registering a function-local static's destructor while exit
// waits for it. An atexit handler or a static's destructor runs too late, under that lock, so the join runs here,
// before the CRT's exit starts.
void __cdecl exit_after_app_jobs(int code) {
    if (!running_app_job) stop_app_jobs();
    g_crt_exit(code);
}

}  // namespace

void join_jobs_before_exit() {
    g_crt_exit = &::exit;
    auto* const image = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    const auto* const nt =
        reinterpret_cast<const IMAGE_NT_HEADERS*>(image + reinterpret_cast<const IMAGE_DOS_HEADER*>(image)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int redirected = 0;
    if (imports.VirtualAddress != 0) {
        for (auto* dll = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(image + imports.VirtualAddress); dll->Name != 0;
             ++dll) {
            for (auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(image + dll->FirstThunk); slot->u1.Function != 0; ++slot) {
                if (slot->u1.Function != reinterpret_cast<ULONG_PTR>(g_crt_exit)) continue;
                DWORD protection = 0;
                if (!VirtualProtect(&slot->u1.Function, sizeof slot->u1.Function, PAGE_READWRITE, &protection)) continue;
                slot->u1.Function = reinterpret_cast<ULONG_PTR>(&exit_after_app_jobs);
                VirtualProtect(&slot->u1.Function, sizeof slot->u1.Function, protection, &protection);
                ++redirected;
            }
        }
    }
    if (redirected == 0) {
        std::fputs("app_jobs: this program does not import exit(), so its background jobs are not joined before static "
                   "destruction\n", stderr);
    }
}

}  // namespace echo::ui
