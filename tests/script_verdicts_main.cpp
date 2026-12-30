// The shipped script verdicts (script_fingerprint.hpp): a verdict is used only for the exact game DLL, generated C++
// and script build it was given for, so a wrong or outdated table never opens a wrong script. Needs no game files.
#include <echo/scripting/script_fingerprint.hpp>

#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

using namespace echo;

namespace {

int g_failed = 0;

void check(bool ok, const char* what) {
    if (!ok) ++g_failed;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
}

std::vector<u8> container_of(const std::string& dll, const std::string& pdb) {
    std::vector<u8> out(16, 0x5a);
    for (const std::string& part : {dll, pdb}) {
        const u32 size = static_cast<u32>(part.size());
        const auto* const size_bytes = reinterpret_cast<const u8*>(&size);
        out.insert(out.end(), size_bytes, size_bytes + sizeof size);
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

}  // namespace

int main(int, char**) {
    constexpr u64 kProven = 0x08317e89cc3ae611, kDiffers = 0x1, kTwice = 0x2;
    const std::string dll = script::stock_dll_sha256(container_of("stock dll", "pdb"));
    const std::string modded_dll = script::stock_dll_sha256(container_of("modded dll", "pdb"));
    const std::string cpp = script::generated_cpp_sha256("int a;"), other_cpp = script::generated_cpp_sha256("int b;");
    const std::string build = script::script_build_basis();

    check(dll.size() == 64 && dll == script::stock_dll_sha256(container_of("stock dll", "another pdb")) && dll != modded_dll,
          "the stock hash covers the DLL and not its debug data");
    std::vector<u8> cut = container_of("stock dll", "pdb");
    cut.resize(24);
    check(script::stock_dll_sha256(cut).empty() && script::stock_dll_sha256({}).empty(), "a cut-off container has no hash");

    std::ostringstream written;
    script::write_lift_verdicts(written, {{kProven, dll, cpp, script::LiftOutcome::Equivalent}, {kDiffers, dll, cpp, script::LiftOutcome::Differs}},
                                build, "test");
    const std::string text = written.str();
    std::string problem;
    const script::LiftVerdicts table = script::LiftVerdicts::parse(text, build, &problem);
    check(table.size() == 2 && problem.empty() && table.find(kProven, dll, cpp) == script::LiftOutcome::Equivalent &&
              table.find(kDiffers, dll, cpp) == script::LiftOutcome::Differs,
          "a table reads back as written");
    check(!table.find(kProven, modded_dll, cpp), "a wrong DLL hash is not accepted as proven");
    check(!table.find(kProven, dll, other_cpp), "other generated C++ is not accepted as proven");
    check(!table.find(kProven, "", "") && !table.find(kTwice, dll, cpp), "no hash, or a script without a row, has no verdict");

    const script::LiftVerdicts other_build = script::LiftVerdicts::parse(text, script::generated_cpp_sha256("other switches"), &problem);
    check(other_build.size() == 0 && !problem.empty(), "a table made with other compile switches or runtime is not used at all");
    problem.clear();
    check(script::LiftVerdicts::parse("asset\tstock_dll\tcpp\tverdict\n", "", &problem).size() == 0 && !problem.empty(),
          "a table that names no build is not used");

    const std::string repeated = "0000000000000002\t" + dll + "\t" + cpp + "\tequivalent\n";
    const script::LiftVerdicts damaged = script::LiftVerdicts::parse(text + repeated + repeated + "0000000000000003\t" + dll, build, &problem);
    check(damaged.size() == 2 && !damaged.find(kTwice, dll, cpp) && damaged.find(kProven, dll, cpp).has_value() && !problem.empty(),
          "a script listed twice and a cut-off row are left out, and the rest still reads");

    std::printf("%s\n", g_failed == 0 ? "ALL PASS" : "FAILED");
    return g_failed == 0 ? 0 : 1;
}
