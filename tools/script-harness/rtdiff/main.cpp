// SCR-RTDIFF: the differential oracle for the emitted module's runtime, run exactly as specified
// before any of it was written.
//
// ★ THE METHOD, FIXED IN ADVANCE (catalog/README.md stage 9):
//   * a SEPARATE, SHORT-LIVED PROCESS -- this one. Never the editor, never a test other work
//     depends on. A crash here is a finding.
//   * THREE PRECONDITIONS, CHECKED STATICALLY FROM THE BODY BYTES BEFORE ANY CALL: no control
//     leaving the body (E8 *or* E9 whose target lands outside it), no indirect calls, no writes to
//     module globals. ★ A function failing any of the three is REFUSED, not called.
//   * BIT-EXACT equality is the pass criterion -- not a tolerance.
//   * COVERAGE is reported, not assumed.
//   * ★ NOTHING SHIPPED CONTAINS A BYTE OF THE ORIGINAL. The loaded module is a TEST FIXTURE; the
//     artifact is `src/scripting/runtime.cpp`, written from what the shipped body does.
//
// The module is mapped with DONT_RESOLVE_DLL_REFERENCES: relocations are applied but no DllMain
// runs and no imports are resolved, which is the least the oracle needs and the least it can do.

#include <echo/scripting/runtime.hpp>
#include <echo/scripting/script_module.hpp>

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
namespace rt = echo::script::runtime;
using echo::i32;
using echo::i64;
using echo::u32;
using echo::u64;
using echo::u8;

namespace {

u64 rng_state = 0x2545F4914F6CDD1DULL;
u64 next_rand() {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

// The precondition gate. Returns an empty string when the body may be executed, otherwise the
// reason it is refused.
std::string refuse_reason(std::span<const u8> b) {
    for (std::size_t i = 0; i < b.size(); ++i) {
        if ((b[i] == 0xE8 || b[i] == 0xE9) && i + 5 <= b.size()) {
            i32 d = 0;
            std::memcpy(&d, b.data() + i + 1, 4);
            const i64 t = static_cast<i64>(i) + 5 + d;
            if (t < 0 || t >= static_cast<i64>(b.size()))
                return "control leaves the body at +" + std::to_string(i);
        }
        if (b[i] == 0xFF && i + 1 < b.size() &&
            ((b[i + 1] & 0x38) == 0x10 || (b[i + 1] & 0x38) == 0x18))
            return "indirect call at +" + std::to_string(i);
        if ((b[i] & 0xF8) == 0x48 && i + 2 < b.size() && b[i + 1] == 0x89 &&
            (b[i + 2] & 0xC7) == 0x05)
            return "writes a module global at +" + std::to_string(i);
    }
    return {};
}

struct Side {
    rt::Thread     t{};
    i32            sent[8]{};
    rt::ThreadData data{};
};

// Both sides start from the SAME 224 raw bytes; only the nine pointer fields are re-pointed into
// each side's own storage, so after the call every one of them must read 0 on both sides and the
// remaining 215 bytes must be untouched and identical.
void materialize(Side& s, const u8 raw[224], const bool sent_null[8], bool data_null,
                 const i32 sent_init[8], i32 refcount) {
    std::memcpy(&s.t, raw, sizeof(rt::Thread));
    for (int i = 0; i < 8; ++i) s.sent[i] = sent_init[i];
    s.data.userdata = nullptr;
    s.data.refcount = refcount;
    s.data.pad_ = 0;
    s.t.data = data_null ? nullptr : &s.data;
    i32** slot[8] = {&s.t.event_sentinel,   &s.t.function_complete_sentinel,
                     &s.t.function_semaphor_sentinel, &s.t.timeline_sentinel,
                     &s.t.while_sentinel,   &s.t.forloop_sentinel,
                     &s.t.repeat_sentinel,  &s.t.r15playcinobjective_sentinel};
    for (int i = 0; i < 8; ++i) *slot[i] = sent_null[i] ? nullptr : &s.sent[i];
}

// ★ THE ABLATIONS. Mode 0 is the real product implementation; 1-5 are the same algorithm with one
//   defect injected. A bit-exact PASS proves nothing until the comparison is shown to go red, and
//   these are the defects a careless reading of the shipped body would actually produce:
//   forgetting to null after a decrement, releasing twice, and dropping one of the three assignments
//   that are easy to skim past. Every one must be CAUGHT; a survivor is a failure of this harness.
void ours(rt::Thread& t, int mode) {
    if (mode == 0) {
        rt::free_thread(t);
        return;
    }
    if (mode != 3) t.currentnode = -1;                       // 3: forgets currentnode
    if (t.data != nullptr) {
        t.data->refcount -= (mode == 2 ? 2 : 1);             // 2: releases the data block twice
        t.data = nullptr;
    }
    const auto rel = [](i32*& p, bool null_it) {
        if (p != nullptr) {
            --*p;
            if (null_it) p = nullptr;
        }
    };
    rel(t.event_sentinel, mode != 1);                        // 1: decrements but does not null
    rel(t.function_complete_sentinel, true);
    rel(t.function_semaphor_sentinel, true);
    rel(t.timeline_sentinel, true);
    if (mode != 5) rel(t.while_sentinel, true);              // 5: skips a sentinel entirely
    rel(t.forloop_sentinel, true);
    rel(t.repeat_sentinel, true);
    rel(t.r15playcinobjective_sentinel, true);
    t.externalfunctioncallmemslot = -1;
    if (mode != 4) t.rootexternalfunctioncallmemslot = -1;   // 4: leaves one memslot valid
}

const char* const kModeName[] = {
    "REAL implementation",         "no null after decrement",  "double release of data",
    "currentnode not set to -1",   "root memslot not cleared", "while_sentinel skipped"};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: rt_diff <container-dir> [cases]\n");
        return 2;
    }
    const fs::path dir = argv[1];
    const int cases = argc > 2 ? std::atoi(argv[2]) : 4096;

    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.is_regular_file()) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::printf("NOT-RUN: no containers in %s\n", dir.string().c_str());
        return 2;
    }

    std::ifstream in(files.front(), std::ios::binary);
    std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    echo::Result<es::ScriptModule> mod =
        es::ScriptModule::open(std::move(bytes), files.front().stem().string());
    if (!mod.ok()) {
        std::printf("NOT-RUN: stage 1 refused %s\n", files.front().string().c_str());
        return 1;
    }
    const es::ScriptModule& m = mod.value();
    const auto sym = m.symbols().find("free_thread");
    if (sym == m.symbols().end()) {
        std::printf("NOT-RUN: %s has no free_thread symbol\n", files.front().stem().string().c_str());
        return 1;
    }
    const echo::Result<std::span<const u8>> body = m.function_body("free_thread");
    if (!body.ok()) {
        std::printf("NOT-RUN: free_thread has no readable body\n");
        return 1;
    }

    // ---- THE GATE. Nothing is loaded or called until the body has been read and cleared. -------
    const std::string refused = refuse_reason(body.value());
    std::printf("module                 %s\n", files.front().stem().string().c_str());
    std::printf("free_thread body       %zu bytes at rva %u\n", body.value().size(), sym->second);
    if (!refused.empty()) {
        std::printf("REFUSED, not called    %s\n", refused.c_str());
        return 1;
    }
    std::printf("preconditions          PASS -- no control leaves the body, no indirect call, "
                "no global write\n");

    const fs::path tmp = fs::temp_directory_path() / "echo_rtdiff_fixture.dll";
    {
        std::ofstream o(tmp, std::ios::binary);
        o.write(reinterpret_cast<const char*>(m.dll().data()),
                static_cast<std::streamsize>(m.dll().size()));
    }
    const HMODULE h = LoadLibraryExW(tmp.wstring().c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (h == nullptr) {
        std::printf("NOT-RUN: LoadLibraryEx failed, GetLastError=%lu\n", GetLastError());
        return 1;
    }
    using Fn = void(__fastcall*)(void*);
    const Fn shipped = reinterpret_cast<Fn>(reinterpret_cast<u8*>(h) + sym->second);
    std::printf("mapped                 base %p, free_thread %p (DONT_RESOLVE_DLL_REFERENCES)\n",
                (void*)h, (void*)shipped);

    int failures = 0, run = 0;
    int cov_data_null = 0, cov_data_set = 0, cov_all_null = 0, cov_all_set = 0, cov_mixed = 0;
    int mismatches[6] = {0, 0, 0, 0, 0, 0};

    for (int mode = 0; mode < 6; ++mode) {
    rng_state = 0x2545F4914F6CDD1DULL;   // same inputs for every mode
    for (int c = 0; c < cases; ++c) {
        u8 raw[sizeof(rt::Thread)];
        for (std::size_t i = 0; i < sizeof(raw); ++i) raw[i] = static_cast<u8>(next_rand() >> 24);

        bool sent_null[8];
        bool data_null;
        if (c == 0) {                       // every reference held
            for (bool& b : sent_null) b = false;
            data_null = false;
        } else if (c == 1) {                // nothing held -- the second-call shape
            for (bool& b : sent_null) b = true;
            data_null = true;
        } else if (c >= 2 && c < 10) {      // exactly one sentinel held
            for (int i = 0; i < 8; ++i) sent_null[i] = (i != c - 2);
            data_null = true;
        } else {
            for (bool& b : sent_null) b = (next_rand() & 1) != 0;
            data_null = (next_rand() & 1) != 0;
        }
        i32 sent_init[8];
        for (i32& v : sent_init) v = static_cast<i32>(next_rand());
        const i32 refcount = static_cast<i32>(next_rand());

        const int held = 8 - static_cast<int>(std::count(sent_null, sent_null + 8, true));
        if (mode == 0) {
            if (data_null) ++cov_data_null; else ++cov_data_set;
            if (held == 0) ++cov_all_null;
            else if (held == 8) ++cov_all_set;
            else ++cov_mixed;
        }

        Side a, b;
        materialize(a, raw, sent_null, data_null, sent_init, refcount);
        materialize(b, raw, sent_null, data_null, sent_init, refcount);

        shipped(&a.t);
        ours(b.t, mode);
        if (mode == 0) ++run;

        // The nine pointer fields must be 0 on both sides; the other 215 bytes must be identical.
        if (std::memcmp(&a.t, &b.t, sizeof(rt::Thread)) != 0) {
            if (mode == 0 && mismatches[mode] < 5) {
                std::printf("  MISMATCH case %d: thread struct differs\n", c);
                const u8* pa = reinterpret_cast<const u8*>(&a.t);
                const u8* pb = reinterpret_cast<const u8*>(&b.t);
                for (std::size_t i = 0; i < sizeof(rt::Thread); ++i)
                    if (pa[i] != pb[i])
                        std::printf("    byte %zu: shipped %02x ours %02x\n", i, pa[i], pb[i]);
            }
            ++mismatches[mode];
            continue;
        }
        if (std::memcmp(a.sent, b.sent, sizeof(a.sent)) != 0) {
            ++mismatches[mode];
            continue;
        }
        if (a.data.refcount != b.data.refcount) {
            ++mismatches[mode];
        }
    }
    }

    FreeLibrary(h);
    std::error_code ec;
    fs::remove(tmp, ec);

    std::printf("\ncases run              %d   (seed 0x2545F4914F6CDD1D, deterministic)\n", run);
    std::printf("  data non-null / null %d / %d\n", cov_data_set, cov_data_null);
    std::printf("  sentinels all-held   %d\n", cov_all_set);
    std::printf("  sentinels none-held  %d\n", cov_all_null);
    std::printf("  sentinels mixed      %d\n", cov_mixed);
    std::printf("  compared per case    %zu struct bytes + 8 sentinels + 1 refcount\n",
                sizeof(rt::Thread));
    std::printf("\n  mode                          mismatches / %d\n", cases);
    for (int mode = 0; mode < 6; ++mode) {
        const bool want_zero = mode == 0;
        const bool ok = want_zero ? mismatches[mode] == 0 : mismatches[mode] > 0;
        if (!ok) ++failures;
        std::printf("  %-28s %7d   %s\n", kModeName[mode], mismatches[mode],
                    want_zero ? (ok ? "PASS bit-exact" : "**FAIL**")
                              : (ok ? "caught" : "**SURVIVED -- harness is blind**"));
    }
    std::printf("\n%s\n",
                failures == 0 ? "PASS -- bit-exact against the shipped body, and every ablation caught"
                              : "FAIL");
    return failures == 0 ? 0 : 1;
}
