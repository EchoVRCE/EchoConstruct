#include <echo/codecs/particle_effect_edit.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace echo::codecs {
namespace {

constexpr std::size_t kDescBytes  = 56;
constexpr std::size_t kParamBytes = 32;
constexpr u32         kWalkShortfall = 48;

template <class T>
T load(std::span<const u8> b, u64 at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

template <class T>
Result<T> refuse(std::string code, std::string message, u64 subject) {
    char hex[19]{};
    std::snprintf(hex, sizeof hex, "0x%016llx", static_cast<unsigned long long>(subject));
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message), hex)});
}

struct KernelLayout {
    std::span<const u8> root_signature;
    std::span<const u8> bindings;   // PSV0's resource count, record size and records
};

// Each DXBC container in file order. A container whose part table does not fit ends the scan.
std::vector<KernelLayout> kernel_layouts(std::span<const u8> b) {
    std::vector<KernelLayout> out;
    constexpr std::array<u8, 4> kMagic{'D', 'X', 'B', 'C'};
    for (u64 at = 0; at + 32 <= b.size();) {
        const auto hit = std::search(b.begin() + static_cast<std::ptrdiff_t>(at), b.end(), kMagic.begin(), kMagic.end());
        if (hit == b.end()) break;
        const u64 start = static_cast<u64>(hit - b.begin());
        if (start + 32 > b.size()) break;
        const u32 size = load<u32>(b, start + 24), parts = load<u32>(b, start + 28);
        if (size < 32 || start + size > b.size() || 32 + u64{parts} * 4 > size) break;
        const std::span<const u8> c = b.subspan(start, size);
        KernelLayout k;
        for (u32 p = 0; p < parts; ++p) {
            const u32 off = load<u32>(c, 32 + p * 4);
            if (u64{off} + 8 > c.size()) continue;
            const u32 len = load<u32>(c, off + 4);
            if (u64{off} + 8 + len > c.size()) continue;
            const std::span<const u8> part = c.subspan(off + 8, len);
            if (std::memcmp(c.data() + off, "RTS0", 4) == 0) k.root_signature = part;
            if (std::memcmp(c.data() + off, "PSV0", 4) == 0 && part.size() >= 4) {
                const u64 info = load<u32>(part, 0);
                if (4 + info <= part.size()) k.bindings = part.subspan(4 + info);
            }
        }
        out.push_back(k);
        at = start + size;
    }
    return out;
}

bool same(std::span<const u8> a, std::span<const u8> b) { return std::ranges::equal(a, b); }

}  // namespace

std::optional<EffectRowAt> effect_row_at(std::span<const u8> cpu, const std::array<u32, 4>& located, EffectEditTable t, u32 row) {
    const std::size_t table = static_cast<std::size_t>(t);
    const u64 desc = kDescBytes * (table + 1);
    if (located[table] == model::kEffectTableUnlocated || desc + kDescBytes > cpu.size()) return std::nullopt;
    const u64 size = load<u64>(cpu, desc + 8), count = load<u64>(cpu, desc + 40);
    if (count == 0 || size % count != 0 || row >= count) return std::nullopt;
    const u64 stride = size / count;
    const u64 start = g_mutant_fx_edit_walk_offset && located[table] >= kWalkShortfall ? located[table] - kWalkShortfall : located[table];
    if (start + size > cpu.size()) return std::nullopt;
    return EffectRowAt{start + row * stride, static_cast<u32>(stride)};
}

std::vector<std::string> graph_layout_differences(std::span<const u8> from, std::span<const u8> to) {
    const std::vector<KernelLayout> a = kernel_layouts(from), b = kernel_layouts(to);
    std::vector<std::string> out;
    if (a.size() != b.size()) {
        out.push_back("kernel count " + std::to_string(a.size()) + " -> " + std::to_string(b.size()));
        return out;
    }
    for (std::size_t k = 0; k < a.size(); ++k) {
        if (!same(a[k].root_signature, b[k].root_signature)) out.push_back("kernel " + std::to_string(k) + " root signature");
        if (!same(a[k].bindings, b[k].bindings)) out.push_back("kernel " + std::to_string(k) + " resource bindings");
    }
    return out;
}

Result<std::vector<u8>> patch_effect_cpu(const model::ParticleEffectEditBody& edit, std::span<const u8> cpu, const EffectGraphFetch& graphs) {
    using Out = std::vector<u8>;
    const u64 subject = static_cast<u64>(edit.base);
    if (!edit.emitters.empty()) {
        return refuse<Out>("PARTICLE.EDIT.COMPOSE_UNAVAILABLE", "composing emitters from several effects is not available yet", subject);
    }
    std::vector<u8> out(cpu.begin(), cpu.end());
    const auto swap_rows = [&](EffectEditTable t, const std::vector<std::pair<u32, Symbol64>>& rows, const char* what) -> Status {
        for (const auto& [row, key] : rows) {
            const std::optional<EffectRowAt> at = effect_row_at(cpu, edit.located, t, row);
            if (!at) {
                const bool located = edit.located[static_cast<std::size_t>(t)] != model::kEffectTableUnlocated;
                return Status({blocking(located ? "PARTICLE.EDIT.ROW_RANGE" : "PARTICLE.EDIT.TABLE_UNVERIFIED",
                                        std::string("the effect's ") + what + (located ? " table has no row " + std::to_string(row)
                                                                                       : " table could not be located, so its rows cannot be swapped"),
                                        std::to_string(row))});
            }
            if (t == EffectEditTable::Graphs && !g_mutant_fx_edit_skip_layout) {
                std::vector<u8> was, now;
                const u64 old_key = load<u64>(cpu, at->at);
                if (!graphs || !graphs(old_key, was) || !graphs(static_cast<u64>(key), now)) {
                    return Status({blocking("PARTICLE.EDIT.GRAPH_MISSING", "the game files do not hold graph " + std::to_string(static_cast<u64>(key))
                                                                                + " or the graph it replaces", std::to_string(row))});
                }
                const std::vector<std::string> differ = graph_layout_differences(was, now);
                if (!differ.empty()) {
                    std::string list;
                    for (const std::string& d : differ) list += (list.empty() ? "" : ", ") + d;
                    return Status({blocking("PARTICLE.EDIT.GRAPH_INCOMPATIBLE",
                                            "graph row " + std::to_string(row) + " can only take a graph that binds like the one it replaces; these differ: " + list,
                                            std::to_string(row))});
                }
            }
            const u64 v = static_cast<u64>(key);
            std::memcpy(out.data() + at->at, &v, sizeof v);
        }
        return {};
    };
    if (Status s = swap_rows(EffectEditTable::Graphs, edit.graphs, "graph"); !s.ok()) return Result<Out>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    if (Status s = swap_rows(EffectEditTable::Textures, edit.textures, "texture"); !s.ok()) return Result<Out>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    if (edit.defaults.empty()) return out;
    const std::optional<EffectRowAt> first = effect_row_at(cpu, edit.located, EffectEditTable::Inputs, 0);
    if (!first || first->stride != kParamBytes) {
        return refuse<Out>("PARTICLE.EDIT.D4_UNVERIFIED", "the effect's input defaults could not be located, so they cannot be edited", subject);
    }
    const u64 count = load<u64>(cpu, kDescBytes * 4 + 40);   // D4's root descriptor
    for (const model::particle::EffectParam& p : edit.defaults) {
        u64 hit = ~u64{0};
        for (u64 r = 0; r < count && hit == ~u64{0}; ++r) {
            if (load<u64>(cpu, first->at + r * kParamBytes) == static_cast<u64>(p.name)) hit = first->at + r * kParamBytes;
        }
        if (hit == ~u64{0} || load<u32>(cpu, hit + 8) != p.raw_type) {
            return refuse<Out>("PARTICLE.EDIT.INPUT_UNKNOWN", "the effect has no input " + std::to_string(static_cast<u64>(p.name)) + " of that type", subject);
        }
        std::memcpy(out.data() + hit + 12, p.v.data(), sizeof p.v);
    }
    return out;
}

Result<std::pair<std::vector<u8>, std::vector<u8>>> lower_particle_effect_edit(const model::ParticleEffectEditBody& edit, std::span<const u8> cpu,
                                                                                std::span<const u8> gpu, const std::array<u8, 32>& base_sha_now,
                                                                                const EffectGraphFetch& graphs) {
    using Out = std::pair<std::vector<u8>, std::vector<u8>>;
    const u64 subject = static_cast<u64>(edit.base);
    if (base_sha_now != edit.base_sha) {
        std::string now;
        for (u8 b : base_sha_now) {
            char two[3];
            std::snprintf(two, sizeof two, "%02x", b);
            now += two;
        }
        return refuse<Out>("PARTICLE.EDIT.BASE_CHANGED", "the game's effect changed since this copy was made (its files now hash to " + now
                                                             + "); make the copy again from the current effect", subject);
    }
    if (!edit.textures.empty() && !gpu.empty()) {
        return refuse<Out>("PARTICLE.EDIT.GPU_HALF_TEXTURE_BOUND",
                           "this effect has a GPU half, which may be built from its texture's sprite outlines, so another texture could "
                           "draw wrongly; its graphs and input defaults can still change. For a different texture, fork a game effect that "
                           "already uses it", subject);
    }
    Result<std::vector<u8>> patched = patch_effect_cpu(edit, cpu, graphs);
    if (!patched.has_value()) return Result<Out>(std::vector<Diagnostic>(patched.diagnostics().begin(), patched.diagnostics().end()));
    return Out{std::move(patched.value()), std::vector<u8>(gpu.begin(), gpu.end())};
}

}  // namespace echo::codecs
