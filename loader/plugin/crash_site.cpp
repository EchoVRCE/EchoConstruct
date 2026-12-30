#include "crash_site.hpp"

#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

namespace echo::maploader::crash_site {
namespace {

constexpr int kMaxFrames = 16;

LogSink                                          g_log;
std::function<void()>                            g_flush;
PVOID                                            g_handler = nullptr;
std::array<std::atomic<std::uintptr_t>, kMaxSites> g_sites{};
thread_local bool                                g_inside = false;

bool crashing_class(DWORD code) {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:
        case EXCEPTION_IN_PAGE_ERROR:
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_PRIV_INSTRUCTION:
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
        case EXCEPTION_STACK_OVERFLOW:
        case 0xC0000374:  // STATUS_HEAP_CORRUPTION, from ntstatus.h
            return true;
        default:
            return false;
    }
}

// Claims a slot for a new fault address; false when it was seen before or every slot is taken.
bool claim_site(std::uintptr_t at) {
    for (std::atomic<std::uintptr_t>& slot : g_sites) {
        std::uintptr_t seen = slot.load();
        if (seen == at) return false;
        if (seen == 0 && slot.compare_exchange_strong(seen, at)) return true;
        if (seen == at) return false;
    }
    return false;
}

void append_location(std::string& out, std::uintptr_t address) {
    HMODULE module = nullptr;
    char    path[MAX_PATH]{};
    char    text[MAX_PATH + 32];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &module) &&
        GetModuleFileNameA(module, path, MAX_PATH) != 0) {
        const char* name = path;
        for (const char* c = path; *c; ++c) {
            if (*c == '\\' || *c == '/') name = c + 1;
        }
        std::snprintf(text, sizeof text, "%s+0x%llx", name,
                      static_cast<unsigned long long>(address - reinterpret_cast<std::uintptr_t>(module)));
    } else {
        std::snprintf(text, sizeof text, "0x%llx", static_cast<unsigned long long>(address));
    }
    out += text;
}

// Plain C frames only: the __try guards the raw stack read when a frame has no unwind data.
int unwind_stack(CONTEXT context, std::uintptr_t* frames) {
    int count = 0;
    __try {
        while (count < kMaxFrames && context.Rip != 0) {
            frames[count++] = context.Rip;
            DWORD64           image_base = 0;
            PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
            if (entry == nullptr) {
                context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
                context.Rsp += 8;
                continue;
            }
            PVOID   handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry, &context, &handler_data,
                             &establisher, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return count;
}

void record(const EXCEPTION_POINTERS& info) {
    const EXCEPTION_RECORD& record = *info.ExceptionRecord;
    const CONTEXT&          context = *info.ContextRecord;
    char                    text[256];
    std::string             line;
    std::snprintf(text, sizeof text, "loader.crash_site code=0x%08lx thread=%lu at=", record.ExceptionCode,
                  GetCurrentThreadId());
    line += text;
    append_location(line, reinterpret_cast<std::uintptr_t>(record.ExceptionAddress));
    if (record.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record.NumberParameters >= 2) {
        const ULONG_PTR kind = record.ExceptionInformation[0];
        std::snprintf(text, sizeof text, " %s 0x%llx", kind == 0 ? "read" : kind == 1 ? "write" : "execute",
                      static_cast<unsigned long long>(record.ExceptionInformation[1]));
        line += text;
    }
    std::snprintf(text, sizeof text, " rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r8=%llx r9=%llx",
                  context.Rax, context.Rbx, context.Rcx, context.Rdx, context.Rsi, context.Rdi, context.R8,
                  context.R9);
    line += text;
    line += " stack:";
    std::uintptr_t frames[kMaxFrames];
    const int      count = unwind_stack(context, frames);
    for (int i = 0; i < count; ++i) {
        line += ' ';
        append_location(line, frames[i]);
    }
    g_log(line);
    if (g_flush) g_flush();
}

LONG CALLBACK on_exception(EXCEPTION_POINTERS* info) {
    if (g_inside || !crashing_class(info->ExceptionRecord->ExceptionCode)) return EXCEPTION_CONTINUE_SEARCH;
    if (!claim_site(reinterpret_cast<std::uintptr_t>(info->ExceptionRecord->ExceptionAddress))) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    g_inside = true;
    try {
        record(*info);
    } catch (...) {
    }
    g_inside = false;
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace

void arm(LogSink log, std::function<void()> flush) {
    if (g_handler != nullptr) return;
    g_log = std::move(log);
    g_flush = std::move(flush);
    g_handler = AddVectoredExceptionHandler(1, &on_exception);
}

void disarm() {
    if (g_handler == nullptr) return;
    RemoveVectoredExceptionHandler(g_handler);
    g_handler = nullptr;
    for (std::atomic<std::uintptr_t>& slot : g_sites) slot.store(0);
}

}  // namespace echo::maploader::crash_site
