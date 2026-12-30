#include "engine_limits.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "engine_limits_pins.hpp"

namespace echo::maploader::limits {
namespace {

std::string spaced_hex(const std::uint8_t* bytes, std::size_t n) {
    std::string out;
    char        b[4];
    for (std::size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, i ? " %02X" : "%02X", bytes[i]);
        out += b;
    }
    return out;
}

std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llX", static_cast<unsigned long long>(v));
    return b;
}

struct Field {
    const char*   key;          // the manifest key
    const char*   log_name;
    std::uint64_t unit;         // bytes per requested unit
    std::uint64_t stock;
    std::uint64_t ceiling;
    std::uint64_t requested = 0;
    std::string   requested_by;

    // Floored at stock, capped at the ceiling; compared in request units so no request can overflow.
    std::uint64_t target() const {
        return std::clamp(requested, stock / unit, ceiling / unit) * unit;
    }
    bool raised() const { return target() > stock; }
};

void put_le(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint64_t value, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) bytes[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
}

Write rewrite(const Site& site, std::uint64_t value) {
    Write w{site.rva, std::vector<std::uint8_t>(site.bytes.begin(), site.bytes.begin() + site.len),
            std::vector<std::uint8_t>(site.bytes.begin(), site.bytes.begin() + site.len), site.code, site.name};
    put_le(w.bytes, site.value_at, value, site.value_bytes);
    return w;
}

// An operator's off switch must not fail open on "STOCK" or a trailing space.
bool is_stock_switch(std::string_view env) {
    constexpr std::string_view kSpace = " \t\r\n";
    const std::size_t          first = env.find_first_not_of(kSpace);
    if (first == std::string_view::npos) return false;
    env = env.substr(first, env.find_last_not_of(kSpace) - first + 1);
    constexpr std::string_view kStock = "stock";
    return std::equal(env.begin(), env.end(), kStock.begin(), kStock.end(),
                      [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; });
}

}  // namespace

Plan plan(const std::vector<MapRequest>& maps, const loader::ByteSource& image, std::string_view env) {
    Plan out;
    Field thread{"thread_scratch_mb", "thread_scratch", 1ull << 20, kStockThreadBytes, kCeilingThreadBytes};
    Field zone{"physics_zone_stack_mb", "physics_zone_stack", 1ull << 20, kStockZoneBytes, kCeilingZoneBytes};
    Field allocs{"stack_max_allocs", "stack_max_allocs", 1, kStockMaxAllocs, kCeilingMaxAllocs};
    Field* const fields[]{&thread, &zone, &allocs};

    for (const MapRequest& m : maps) {
        for (const std::string& note : m.notes) out.lines.push_back("loader.limits.ignored " + m.map + ": " + note);
        const std::uint64_t asked[]{m.request.thread_scratch_mb, m.request.physics_zone_stack_mb, m.request.stack_max_allocs};
        for (std::size_t i = 0; i < 3; ++i) {
            if (asked[i] > fields[i]->requested) {
                fields[i]->requested = asked[i];
                fields[i]->requested_by = m.map;
            }
        }
    }
    for (const Field* f : fields) {
        if (f->requested > f->ceiling / f->unit) {
            out.lines.push_back(std::string("loader.limits.clamped ") + f->key + " " + std::to_string(f->requested) +
                                " requested by " + f->requested_by + " -> ceiling " + std::to_string(f->ceiling / f->unit));
        }
    }
    const bool any_raise = thread.raised() || zone.raised() || allocs.raised();
    if (!any_raise) {
        out.lines.push_back("loader.limits.stock (no installed map requests limits above stock)");
        return out;
    }
    if (is_stock_switch(env)) {
        out.outcome = Outcome::Disabled;
        out.lines.push_back("loader.limits.stock ECHOMAPS_LIMITS=stock: nothing patched although installed maps request "
                            "raised limits");
        return out;
    }
    if (!env.empty()) {
        out.lines.push_back("loader.limits.env ECHOMAPS_LIMITS=" + std::string(env) + " is not \"stock\"; ignored");
    }

    bool mismatch = false;
    for (const Site* site : kSites) {
        std::uint8_t live[16]{};
        const bool   read = image.read(site->rva, live, site->len);
        mismatch = mismatch || !read || std::memcmp(live, site->bytes.data(), site->len) != 0;
        if (!read) {
            out.lines.push_back(std::string("loader.limits.refused ") + site->name + " @ rva " + hex(site->rva) + ": unreadable");
        } else if (std::memcmp(live, site->bytes.data(), site->len) != 0) {
            out.lines.push_back(std::string("loader.limits.refused ") + site->name + " @ rva " + hex(site->rva) +
                                ": expected " + spaced_hex(site->bytes.data(), site->len) + ", found " +
                                spaced_hex(live, site->len));
        }
    }
    if (mismatch) {
        out.outcome = Outcome::Refused;
        out.lines.push_back("loader.limits.refused nothing patched: this echovr.exe is not the build the stack allocator "
                            "sites were read from; the game runs stock limits");
        return out;
    }

    std::uint64_t callback = 0;
    std::uint32_t tls_slot = 0;
    const bool    readable = image.read(kRvaThreadInitCallback, reinterpret_cast<std::uint8_t*>(&callback), 8) &&
                          image.read(kRvaScratchTlsSlot, reinterpret_cast<std::uint8_t*>(&tls_slot), 4);
    if (!readable || callback != 0 || tls_slot != 0) {
        out.outcome = Outcome::Late;
        out.lines.push_back(
            readable ? "loader.limits.late thread memory init has already run (callback=" + hex(callback) +
                           ", slot=" + hex(tls_slot) +
                           "); nothing patched, a raise now would leave existing threads at the stock size"
                     : std::string("loader.limits.late the thread-init globals are unreadable; nothing patched"));
        return out;
    }

    out.outcome = Outcome::Apply;
    if (thread.raised()) out.writes.push_back(rewrite(kThreadSize, thread.target()));
    if (zone.raised()) out.writes.push_back(rewrite(kZoneSize, zone.target()));
    if (allocs.raised()) {
        for (const Site* s : {&kThreadMaxAllocs, &kZoneMaxAllocs, &kAllocCountCheck, &kCanAllocCountCheck}) {
            out.writes.push_back(rewrite(*s, allocs.target()));
        }
    }
    for (const Field* f : fields) {
        if (!f->raised()) continue;
        out.applied.push_back(std::string("loader.limits.applied ") + f->log_name + " " + std::to_string(f->stock) + " -> " +
                            std::to_string(f->target()) + " (max request: " + f->requested_by + "; cap " +
                            std::to_string(f->ceiling) + ")");
    }
    return out;
}

bool apply(const Plan& plan, std::uintptr_t image_base, std::string& error, std::vector<std::string>& warnings) {
    // False only when the page could not be made writable, and then nothing was written.
    const auto put = [&](const Write& w, const std::vector<std::uint8_t>& bytes) {
        void* at = reinterpret_cast<void*>(image_base + w.rva);
        DWORD old = 0;
        if (!VirtualProtect(at, bytes.size(), w.code ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &old)) return false;
        std::memcpy(at, bytes.data(), bytes.size());
        if (!VirtualProtect(at, bytes.size(), old, &old)) {
            warnings.push_back(std::string("loader.limits.protection ") + w.name + ": written, but the page stays writable (error " +
                               std::to_string(GetLastError()) + ")");
        }
        if (w.code) FlushInstructionCache(GetCurrentProcess(), at, bytes.size());
        return true;
    };
    for (std::size_t i = 0; i < plan.writes.size(); ++i) {
        if (put(plan.writes[i], plan.writes[i].bytes)) continue;
        const DWORD code = GetLastError();
        std::string stuck;
        for (std::size_t k = 0; k < i; ++k) {
            if (!put(plan.writes[k], plan.writes[k].original)) stuck += std::string(stuck.empty() ? "" : ", ") + plan.writes[k].name;
        }
        error = std::string("VirtualProtect failed at ") + plan.writes[i].name + " (error " + std::to_string(code) + "); " +
                (stuck.empty() ? "the " + std::to_string(i) + " site(s) written before it were restored"
                               : "these sites could not be put back and keep the raised value: " + stuck);
        return false;
    }
    return true;
}

}  // namespace echo::maploader::limits
