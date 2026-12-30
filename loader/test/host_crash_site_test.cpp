// The crash-site recorder: a real access violation, caught by the test's own __except, must leave one
// loader.crash_site line naming the fault, its module and its stack; a repeat or a benign code must not.

#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "crash_site.hpp"

namespace {

namespace cs = echo::maploader::crash_site;

int                      g_checks = 0;
int                      g_failures = 0;
std::vector<std::string> g_lines;

void expect(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("\n    FAIL: %s", what.c_str());
    }
}

__declspec(noinline) int read_through(volatile int* p) { return *p; }

bool fault_once() {
    __try {
        read_through(reinterpret_cast<volatile int*>(0x10));
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return true;
    }
    return false;
}

bool raise_benign() {
    __try {
        RaiseException(0xE0000001u, 0, 0, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
    return false;
}

bool has(const std::string& line, const char* part) { return line.find(part) != std::string::npos; }

}  // namespace

int test_crash_site(int& checks) {
    g_checks = 0;
    g_failures = 0;
    g_lines.clear();
    int flushes = 0;
    cs::arm([](std::string_view line) { g_lines.emplace_back(line); }, [&flushes] { ++flushes; });

    expect(fault_once(), "the test's own handler still catches the fault (the recorder continues the search)");
    expect(g_lines.size() == 1, "one access violation logs one line (" + std::to_string(g_lines.size()) + ")");
    if (!g_lines.empty()) {
        const std::string& line = g_lines.front();
        expect(has(line, "loader.crash_site code=0xc0000005"), "the line names the code: " + line);
        expect(has(line, " read 0x10 "), "the line names the faulting access: " + line);
        expect(has(line, "at=maploader_host_test.exe+0x"), "the fault is located as module+offset: " + line);
        const std::size_t stack = line.find(" stack: ");
        expect(stack != std::string::npos && line.find("maploader_host_test.exe+0x", stack) != std::string::npos,
               "the unwound stack reaches the caller's module: " + line);
    }
    expect(flushes == 1, "the log is flushed once per recorded site (" + std::to_string(flushes) + ")");

    fault_once();
    expect(g_lines.size() == 1, "a repeat of the same site is not logged again");
    raise_benign();
    expect(g_lines.size() == 1, "a non-crashing exception code is not logged");

    cs::disarm();
    fault_once();
    expect(g_lines.size() == 1, "after disarm nothing is logged");

    checks = g_checks;
    return g_failures;
}
