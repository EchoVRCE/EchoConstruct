// core_tests <suite> [args...]: every suite of tests/tests.cmake in one executable. Each suite's source keeps its own
// main(), renamed to <suite>_main by the build.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define SUITE(name) int name##_main(int argc, char** argv);
#include "core_suites.inc"
#undef SUITE

namespace {

struct Suite {
    const char* name;
    int (*run)(int argc, char** argv);
};

constexpr Suite kSuites[] = {
#define SUITE(name) {#name, name##_main},
#include "core_suites.inc"
#undef SUITE
};

const Suite* find(const char* name) {
    for (const Suite& s : kSuites)
        if (name && std::strcmp(s.name, name) == 0) return &s;
    return nullptr;
}

}  // namespace

int main(int argc, char** argv) {
    if (const Suite* suite = argc > 1 ? find(argv[1]) : nullptr) {
        _putenv_s("ECHO_CORE_SUITE", suite->name);
        argv[1] = argv[0];
        return suite->run(argc - 1, argv + 1);
    }
    // A suite that starts this executable again passes its own arguments only.
    if (const Suite* suite = find(std::getenv("ECHO_CORE_SUITE"))) return suite->run(argc, argv);
    std::printf("usage: core_tests <suite> [args...]\n");
    for (const Suite& s : kSuites) std::printf("  %s\n", s.name);
    return 2;
}
