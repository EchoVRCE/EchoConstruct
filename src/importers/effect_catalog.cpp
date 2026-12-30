#include <echo/importers/effect_catalog.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace echo::importers {
namespace fs       = std::filesystem;
namespace particle = model::particle;
namespace {

constexpr std::string_view kEffectDir    = "CGParticleEffectResourceWin10";
constexpr std::string_view kGraphDir     = "CGParticleGraphResourceWin10";
constexpr std::string_view kEmitterCrDir = "CParticleEffectCRWin10";
constexpr std::array<std::string_view, 3> kTextureDirs{"CGTextureResourceWin10", "CGTextureStreamingResourceWin10",
                                                       "RawTexturePackfileWin10"};
constexpr std::size_t kRoots      = 7;
constexpr std::size_t kDescBytes  = 56;
constexpr u64         kMaxDelta   = 56;   // the largest measured walk shortfall (48) plus two 4 B steps
constexpr std::size_t kParamBytes = 32;

// The inputs the graphs read by name; a D4 row whose name is none of these and not in echo_symbols does not validate.
constexpr std::array<std::string_view, 12> kKnownInputs{
    "EmitterScaleX",     "EmitterScaleY", "EmitterScaleZ", "ParticleScaleX", "ParticleScaleY", "ParticleLifeScale",
    "EmissionRateScale", "ForceScale",    "SpawnColor",    "ColorScale",     "begin_color",    "end_color"};

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }

u64 hash_of_stem(std::string_view stem) {
    if (stem.starts_with("0x") || stem.starts_with("0X")) {
        u64 value = 0;
        const std::string_view digits = stem.substr(2);
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        if (ec == std::errc{} && end == digits.data() + digits.size()) return value;
    }
    return hash_of(stem);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

std::string hex_name(u64 v) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llx", static_cast<unsigned long long>(v));
    return text;
}

template <class T>
T load(std::span<const u8> b, u64 at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

// "0x<16 hex>\t<name>\t<flag>" per line, beside the executable as the editor ships it.
class SymbolNames {
public:
    static const SymbolNames& get() {
        static const SymbolNames names;
        return names;
    }
    const std::string_view* find(u64 v) const {
        const auto it = names_.find(v);
        return it == names_.end() ? nullptr : &it->second;
    }

private:
    SymbolNames() {
        std::wstring module(32768, L'\0');
        module.resize(GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size())));
        std::ifstream in(fs::path(module).parent_path() / "echo_symbols.tsv", std::ios::binary);
        if (!in) return;
        text_.assign(std::istreambuf_iterator<char>(in), {});
        names_.reserve(text_.size() / 48);
        const std::string_view text(text_);
        std::size_t at = 0;
        while (at < text.size()) {
            std::size_t end = text.find('\n', at);
            if (end == std::string_view::npos) end = text.size();
            const std::string_view line = text.substr(at, end - at);
            at = end + 1;
            if (line.size() < 20 || line[0] != '0' || line[1] != 'x' || line[18] != '\t') continue;
            u64 v = 0;
            if (std::from_chars(line.data() + 2, line.data() + 18, v, 16).ptr != line.data() + 18) continue;
            std::string_view name = line.substr(19);
            name = name.substr(0, name.find('\t'));
            if (!name.empty() && name.back() == '\r') name.remove_suffix(1);
            if (!name.empty()) names_.try_emplace(v, name);
        }
    }
    std::string                                text_;
    std::unordered_map<u64, std::string_view> names_;
};

struct Desc {
    u64 size{};
    u64 count{};
};

// `alignment` is 0x20 for an effect asset's tables and 0 for an emitter table's head.
std::optional<Desc> table_desc(std::span<const u8> b, u64 at, u64 alignment = 0x20) {
    if (at + kDescBytes > b.size()) return std::nullopt;
    const u64 offset = load<u64>(b, at), size = load<u64>(b, at + 8), x10 = load<u64>(b, at + 16);
    const u32 x18 = load<u32>(b, at + 24), flags = load<u32>(b, at + 28);
    const u64 x20 = load<u64>(b, at + 32), count = load<u64>(b, at + 40), capacity = load<u64>(b, at + 48);
    if (offset != 0 || flags != 1 || x20 != alignment || x10 != 0 || x18 != 0 || count > capacity || capacity >= (u64{1} << 20)) return std::nullopt;
    if (count == 0 ? size != 0 : (size == 0 || size % count != 0)) return std::nullopt;
    return Desc{size, count};
}

std::optional<u64> memblock_size(std::span<const u8> b, u64 at) {
    if (at + 32 > b.size()) return std::nullopt;
    const u64 offset = load<u64>(b, at), size = load<u64>(b, at + 8), x10 = load<u64>(b, at + 16);
    const u32 x18 = load<u32>(b, at + 24), flags = load<u32>(b, at + 28);
    if (offset != 0 || flags != 1 || x10 != 0 || x18 != 0 || size == 0 || size >= (u64{1} << 22)) return std::nullopt;
    return size;
}

constexpr u64 align8(u64 x) { return (x + 7) & ~u64{7}; }

// Data follows the root descriptors, 8-aligned; descriptors and 32 B memblocks inside a table's rows lay out their
// data depth-first after the parent's (PARTICLES §1.3). The walk computes where each root's data would start; the
// file carries an unmodelled field, so the true start is located per table by the window scan below.
std::optional<u64> walk_table(std::span<const u8> b, u64 at, Desc d, int depth) {
    if (depth > 8 || d.size > b.size()) return std::nullopt;
    const u64 stride = d.size / d.count;
    u64       next   = at + d.size;
    for (u64 row = 0; row < d.count; ++row) {
        const u64 row_begin = at + row * stride;
        if (row_begin >= b.size()) break;
        const u64 row_end = std::min<u64>(row_begin + stride, b.size());
        for (u64 o = row_begin; o + 32 <= row_end;) {
            if (o + kDescBytes <= row_end) {
                if (const std::optional<Desc> child = table_desc(b, o)) {
                    if (child->count != 0) {
                        const std::optional<u64> after = walk_table(b, align8(next), *child, depth + 1);
                        if (!after) return std::nullopt;
                        next = *after;
                    }
                    o += kDescBytes;
                    continue;
                }
            }
            if (const std::optional<u64> block = memblock_size(b, o)) {
                next = align8(next) + *block;
                o += 32;
                continue;
            }
            o += 8;
        }
    }
    return next;
}

struct Roots {
    std::array<Desc, kRoots> desc{};
    std::array<u64, kRoots>  start{};
};

std::optional<Roots> walk_roots(std::span<const u8> b) {
    Roots r;
    u64   next = kDescBytes * kRoots;
    for (std::size_t i = 0; i < kRoots; ++i) {
        const std::optional<Desc> d = table_desc(b, i * kDescBytes);
        if (!d) return std::nullopt;
        r.desc[i]  = *d;
        r.start[i] = align8(next);
        if (d->count == 0) continue;
        const std::optional<u64> after = walk_table(b, r.start[i], *d, 0);
        if (!after) return std::nullopt;
        next = *after;
    }
    return r;
}

// Exactly one window walk + δ (δ = 0, 4, ..., kMaxDelta) whose every row validates, else nullopt.
template <class RowOk>
std::optional<u64> locate(std::span<const u8> b, u64 walk, Desc d, RowOk&& row_ok) {
    const u64 stride    = d.size / d.count;
    const u64 max_delta = g_mutant_effect_delta0_only ? 0 : kMaxDelta;
    u64       found = 0, hits = 0;
    for (u64 delta = 0; delta <= max_delta; delta += 4) {
        const u64 at = walk + delta;
        if (at + d.size > b.size()) break;
        bool ok = true;
        for (u64 row = 0; ok && row < d.count; ++row) ok = row_ok(b.subspan(at + row * stride, stride));
        if (!ok) continue;
        if (++hits == 1) found = at;
        if (g_mutant_effect_first_window) break;
    }
    if (hits != 1) return std::nullopt;
    return found;
}

struct CorpusTypes {
    u64              graph{};
    std::vector<u64> textures;
    std::vector<u64> all;   // every folder's type, for D3's "a file of any type"
};

CorpusTypes corpus_types(const fs::path& corpus) {
    CorpusTypes     t;
    std::error_code ec;
    for (const fs::directory_entry& d : fs::directory_iterator(corpus, ec)) {
        if (!d.is_directory(ec)) continue;
        const std::string name = path_utf8(d.path().filename());
        const u64         type = hash_of_stem(name);
        t.all.push_back(type);
        const std::string low = lower(name);
        if (low == lower(kGraphDir)) t.graph = type;
        for (std::string_view tex : kTextureDirs)
            if (low == lower(tex)) t.textures.push_back(type);
    }
    return t;
}

std::array<f32, 3> rgb_of(const particle::EffectParam& p) {
    if (p.type == particle::ParamType::Real) return {p.v[0], p.v[0], p.v[0]};
    return {p.v[0], p.v[1], p.v[2]};
}

// A stock emitter row (CParticleEffectCRWin10, 152 B from 0x38): actorid u16 @16, numpooled u16 @18, the effect @32,
// the effectparams descriptor @96. Each row's 32 B params follow all the rows, in row order.
constexpr std::size_t kCrRows = 0x38, kCrRow = 152;

struct StockRow {
    u64                                 effect{};
    u16                                 numpooled{};
    std::size_t                         level{};
    DonorRow                            donor;
    std::vector<particle::EffectParam> params;
};

bool read_emitter_table(std::span<const u8> b, std::size_t level, const std::string& level_name, std::vector<StockRow>& out) {
    const std::optional<Desc> head = table_desc(b, 0, 0);
    if (!head || head->size != head->count * kCrRow || kCrRows + head->size > b.size()) return false;
    std::vector<StockRow> rows;
    u64 params_at = kCrRows + head->size;
    for (u64 i = 0; i < head->count; ++i) {
        const std::span<const u8> row = b.subspan(kCrRows + i * kCrRow, kCrRow);
        const std::optional<Desc> pd  = table_desc(row, 96);
        if (!pd || (pd->count != 0 && pd->size != pd->count * kParamBytes) || params_at + pd->size > b.size()) return false;
        StockRow r;
        r.effect    = load<u64>(row, 32);
        r.numpooled = load<u16>(row, 18);
        r.level     = level;
        r.donor     = DonorRow{level_name, load<u16>(row, 16), static_cast<u32>(i), std::vector<u8>(row.begin(), row.end())};
        if (pd->count != 0) {
            Result<std::vector<particle::EffectParam>> p = particle::decode_param_bytes(b.subspan(params_at, pd->size));
            if (!p.has_value()) return false;
            r.params = std::move(p.value());
        }
        params_at += pd->size;
        rows.push_back(std::move(r));
    }
    std::ranges::move(rows, std::back_inserter(out));
    return true;
}

std::vector<fs::path> files_in(const fs::path& dir) {
    std::vector<fs::path> files;
    std::error_code       ec;
    for (const fs::directory_entry& f : fs::directory_iterator(dir, ec))
        if (f.is_regular_file(ec)) files.push_back(f.path());
    std::ranges::sort(files);
    return files;
}

u8 draw_bits_of_graph(const CorpusResources& corpus, u64 graph_type, u64 graph) {
    static const std::array<u64, 3> entries{hash_of("BillboardUpdate"), hash_of("RibbonUpdate"), hash_of("MeshUpdate")};
    const fs::path* path = corpus.find(graph_type, graph);
    if (path == nullptr) return 0;
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
    if (!bytes.has_value()) return 0;
    const std::span<const u8> b = bytes.value();
    u8 bits = 0;
    for (u64 at = 0; at + 8 <= b.size(); at += 8) {
        const u64 v = load<u64>(b, at);
        for (std::size_t k = 0; k < entries.size(); ++k)
            if (v == entries[k]) bits |= static_cast<u8>(1u << k);
    }
    return bits;
}

EffectDraw draw_of(u8 bits) {
    switch (bits) {
        case 0: return EffectDraw::Unknown;
        case 1: return EffectDraw::Billboard;
        case 2: return EffectDraw::Ribbon;
        case 4: return EffectDraw::Mesh;
        default: return EffectDraw::Mixed;
    }
}

bool names_colour(std::string_view label) {
    const std::string low = lower(label);
    return low.find("color") != std::string::npos || low.find("colour") != std::string::npos;
}

}  // namespace

std::shared_ptr<const EffectCatalog> EffectCatalog::build(const fs::path& corpus) {
    const auto started = std::chrono::steady_clock::now();
    auto       out     = std::make_shared<EffectCatalog>();
    const auto finish  = [&] {
        out->stats_.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        return std::shared_ptr<const EffectCatalog>(std::move(out));
    };

    std::error_code ec;
    if (!fs::is_directory(corpus / kEffectDir, ec)) {
        out->stats_.unavailable = "No stock particle effects: the game's extracted files at '" + path_utf8(corpus) +
                                  "' have no " + std::string(kEffectDir) + " folder. Set the extracted corpus in Settings.";
        return finish();
    }
    Result<std::shared_ptr<const CorpusResources>> opened = CorpusResources::shared(corpus);
    if (!opened.has_value()) {
        const auto diags = opened.diagnostics();
        out->stats_.unavailable = "No stock particle effects: " + (diags.empty() ? std::string("the game's files could not be listed.") : diags.front().message);
        return finish();
    }
    const CorpusResources& files   = *opened.value();
    const CorpusTypes      types   = corpus_types(corpus);
    const SymbolNames&     symbols = SymbolNames::get();

    std::unordered_map<u64, std::string_view> known_inputs;
    for (std::string_view n : kKnownInputs) known_inputs.emplace(hash_of(n), n);
    const auto label_of = [&](u64 v) -> std::optional<std::string> {
        if (const std::string_view* s = symbols.find(v)) return std::string(*s);
        if (const auto it = known_inputs.find(v); it != known_inputs.end()) return std::string(it->second);
        return std::nullopt;
    };

    const auto key_in = [&](std::span<const u8> row, std::span<const u64> in_types) {
        if (row.size() < 8) return false;
        const u64 key = load<u64>(row, 0);
        return std::ranges::any_of(in_types, [&](u64 t) { return files.find(t, key) != nullptr; });
    };
    const std::array<u64, 1> graph_types{types.graph};
    const auto d4_row_ok = [&](std::span<const u8> row) {
        if (row.size() != kParamBytes) return false;
        if (load<u32>(row, 8) > 3 || load<u32>(row, 28) != 0) return false;
        for (u64 at = 12; at < 28; at += 4)
            if (!std::isfinite(load<f32>(row, at))) return false;
        const u64 name = load<u64>(row, 0);
        return symbols.find(name) != nullptr || known_inputs.contains(name);
    };

    std::unordered_map<u64, u8> graph_bits;
    for (const fs::path& path : files_in(corpus / kEffectDir)) {
        StockEffect e;
        e.name  = hash_of_stem(path_utf8(path.stem()));
        e.label = label_of(e.name).value_or("effect " + hex_name(e.name));
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
        const std::optional<Roots> roots = bytes.has_value() ? walk_roots(bytes.value()) : std::nullopt;
        if (!roots) {
            ++out->stats_.unreadable;
            out->effects_.push_back(std::move(e));
            continue;
        }
        const std::span<const u8> b = bytes.value();
        std::array<std::vector<u64>*, 3> keys{&e.graphs, &e.textures, &e.meshes};
        for (std::size_t t = 0; t < 4; ++t) {
            const Desc d = roots->desc[t + 1];
            if (d.count == 0) {   // nothing to locate: the table is known to be empty
                e.table_verified[t] = true;
                e.table_offset[t]   = static_cast<u32>(roots->start[t + 1]);
                continue;
            }
            std::optional<u64> at;
            switch (t) {
                case 0: at = locate(b, roots->start[1], d, [&](auto row) { return key_in(row, graph_types); }); break;
                case 1: at = locate(b, roots->start[2], d, [&](auto row) { return key_in(row, types.textures); }); break;
                case 2: at = locate(b, roots->start[3], d, [&](auto row) { return key_in(row, types.all); }); break;
                default: at = locate(b, roots->start[4], d, d4_row_ok); break;
            }
            if (!at) {
                ++out->stats_.refs_unverified[t];
                continue;
            }
            e.table_verified[t] = true;
            e.table_offset[t]   = static_cast<u32>(*at);
            if (t < 3) {
                const u64 stride = d.size / d.count;
                for (u64 row = 0; row < d.count; ++row) keys[t]->push_back(load<u64>(b, *at + row * stride));
            } else {
                Result<std::vector<particle::EffectParam>> defaults = particle::decode_param_bytes(b.subspan(*at, d.size));
                if (defaults.has_value()) {
                    e.defaults = std::move(defaults.value());
                } else {
                    e.table_verified[3] = false;
                    ++out->stats_.refs_unverified[3];
                }
            }
        }
        e.d4_verified = e.table_verified[3];
        u8 bits = 0;
        for (u64 g : e.graphs) {
            auto [it, fresh] = graph_bits.try_emplace(g);
            if (fresh) it->second = draw_bits_of_graph(files, types.graph, g);
            bits |= it->second;
        }
        e.draw = draw_of(bits);
        for (const particle::EffectParam& p : e.defaults) {
            const u64 n = static_cast<u64>(p.name);
            if (std::ranges::any_of(e.params, [&](const EffectParamName& q) { return q.name == p.name; })) continue;
            std::string label = label_of(n).value_or("param " + hex_name(n));
            const bool  colour = names_colour(label);
            e.params.push_back(EffectParamName{p.name, std::move(label), p.type, colour, 0});
            if (n == hash_of("begin_color")) e.base_colour = rgb_of(p);
            if (n == hash_of("end_color")) e.end_colour = rgb_of(p);
        }
        out->effects_.push_back(std::move(e));
    }
    std::unordered_map<u64, u32> index;
    for (u32 i = 0; i < out->effects_.size(); ++i) index.emplace(out->effects_[i].name, i);

    std::vector<StockRow>    rows;
    std::vector<std::string> levels;
    for (const fs::path& path : files_in(corpus / kEmitterCrDir)) {
        const std::string stem = path_utf8(path.stem());
        std::string       level = stem;
        if (const u64 v = hash_of_stem(stem); hex_name(v) == lower(stem)) level = label_of(v).value_or(stem);
        Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(path);
        if (!bytes.has_value() || !read_emitter_table(bytes.value(), levels.size(), level, rows)) {
            ++out->stats_.tables_unread;
            continue;
        }
        levels.push_back(std::move(level));
    }
    std::unordered_map<u64, std::vector<u32>> rows_of;
    for (u32 i = 0; i < rows.size(); ++i) {
        const StockRow& r = rows[i];
        const auto      it = index.find(r.effect);
        if (it == index.end()) {
            ++out->stats_.rows_missing;
            if (std::ranges::find(out->stats_.missing, r.effect) == out->stats_.missing.end()) out->stats_.missing.push_back(r.effect);
            continue;
        }
        rows_of[r.effect].push_back(i);
        StockEffect& e = out->effects_[it->second];
        ++e.placed;
        if (std::ranges::find(e.levels, levels[r.level]) == e.levels.end()) e.levels.push_back(levels[r.level]);
        for (const particle::EffectParam& p : r.params) {
            auto q = std::ranges::find(e.params, p.name, &EffectParamName::name);
            if (q == e.params.end()) {
                std::string label = label_of(static_cast<u64>(p.name)).value_or("param " + hex_name(static_cast<u64>(p.name)));
                const bool  colour = names_colour(label);
                q = e.params.insert(e.params.end(), EffectParamName{p.name, std::move(label), p.type, colour, 0});
            }
            ++q->seen;
        }
    }
    // The donor is the effect's first row in the level that places it most.
    for (auto& [effect, mine] : rows_of) {
        std::vector<u32> per_level(levels.size());
        for (u32 i : mine) ++per_level[rows[i].level];
        const std::size_t best = static_cast<std::size_t>(std::ranges::max_element(per_level) - per_level.begin());
        const u32 row = *std::ranges::find_if(mine, [&](u32 i) { return rows[i].level == best; });
        out->effects_[index.at(effect)].donor = rows[row].donor;
    }
    // Per draw kind: the first row whose numpooled is the most common among rows of effects of that kind (all rows
    // when no placed effect has that kind).
    for (std::size_t kind = 0; kind < out->fallback_.size(); ++kind) {
        std::vector<u32> pool;
        for (u32 i = 0; i < rows.size(); ++i) {
            const auto it = index.find(rows[i].effect);
            if (it != index.end() && static_cast<std::size_t>(out->effects_[it->second].draw) == kind) pool.push_back(i);
        }
        if (pool.empty())
            for (u32 i = 0; i < rows.size(); ++i) pool.push_back(i);
        if (pool.empty()) continue;
        std::map<u16, u32> counts;
        for (u32 i : pool) ++counts[rows[i].numpooled];
        const u16 common = std::ranges::max_element(counts, {}, &std::pair<const u16, u32>::second)->first;
        out->fallback_[kind] = rows[*std::ranges::find_if(pool, [&](u32 i) { return rows[i].numpooled == common; })].donor;
    }

    std::ranges::sort(out->effects_, [](const StockEffect& a, const StockEffect& b) {
        return a.placed != b.placed ? a.placed > b.placed : a.label < b.label;
    });
    for (u32 i = 0; i < out->effects_.size(); ++i) {
        const StockEffect& e = out->effects_[i];
        out->by_name_.emplace(e.name, i);
        std::string key = lower(e.label);
        out->by_label_.emplace(key, i);
        out->search_keys_.push_back(std::move(key) + " " + hex_name(e.name));
    }
    return finish();
}

Result<std::shared_ptr<const EffectCatalog>> EffectCatalog::shared(const fs::path& corpus) {
    struct Cached {
        u64                                  stamp{};
        std::shared_ptr<const EffectCatalog> catalog;
    };
    static std::mutex                              mutex;
    static std::unordered_map<std::string, Cached> cache;
    // Rebuilt when a folder the catalog reads gains or loses a file, so a test's scratch corpus is never stale.
    u64 stamp = 0;
    for (std::string_view dir : {kEffectDir, kGraphDir, kEmitterCrDir}) {
        std::error_code ec;
        const auto      t = fs::last_write_time(corpus / dir, ec);
        stamp = stamp * 1000003u ^ (ec ? 0 : static_cast<u64>(t.time_since_epoch().count()));
    }
    const std::string           key = path_utf8(corpus.lexically_normal());
    const std::lock_guard<std::mutex> lock(mutex);
    Cached& slot = cache[key];
    if (!slot.catalog || slot.stamp != stamp) slot = {stamp, build(corpus)};
    return slot.catalog;
}

std::span<const StockEffect> EffectCatalog::all() const noexcept { return effects_; }

const StockEffect* EffectCatalog::find(u64 name) const noexcept {
    const auto it = by_name_.find(name);
    return it == by_name_.end() ? nullptr : &effects_[it->second];
}

const StockEffect* EffectCatalog::find_label(std::string_view label) const noexcept {
    const auto it = by_label_.find(lower(label));
    return it == by_label_.end() ? nullptr : &effects_[it->second];
}

std::vector<const StockEffect*> EffectCatalog::search(std::string_view q, std::size_t limit) const {
    const std::string               needle = lower(q);
    std::vector<const StockEffect*> found;
    for (std::size_t i = 0; i < effects_.size() && found.size() < limit; ++i)
        if (search_keys_[i].find(needle) != std::string::npos) found.push_back(&effects_[i]);
    return found;
}

const DonorRow& EffectCatalog::fallback_donor(EffectDraw draw) const {
    return fallback_[std::min<std::size_t>(static_cast<std::size_t>(draw), fallback_.size() - 1)];
}

const EffectCatalogStats& EffectCatalog::stats() const noexcept { return stats_; }

std::optional<std::array<f32, 3>> effective_colour(const StockEffect* effect, std::span<const particle::EffectParam> overrides) {
    if (effect == nullptr || !effect->base_colour) return std::nullopt;
    // A placement's value wins over the effect's default; an input set by neither multiplies by 1.
    const auto multiplier = [&](u64 name) -> std::array<f32, 3> {
        const auto named = [&](const particle::EffectParam& p) { return static_cast<u64>(p.name) == name; };
        if (const auto it = std::ranges::find_if(overrides, named); it != overrides.end()) return rgb_of(*it);
        if (const auto it = std::ranges::find_if(effect->defaults, named); it != effect->defaults.end()) return rgb_of(*it);
        return {1, 1, 1};
    };
    static const u64 kColorScale = hash_of("ColorScale"), kSpawnColor = hash_of("SpawnColor");
    std::array<f32, 3> colour = *effect->base_colour;
    for (u64 name : {kColorScale, kSpawnColor}) {
        if (name == kSpawnColor && g_mutant_effect_ignore_spawn_colour) continue;
        const std::array<f32, 3> m = multiplier(name);
        if (m[0] == 0 && m[1] == 0 && m[2] == 0) return std::nullopt;   // set at run time
        for (std::size_t c = 0; c < 3; ++c) colour[c] *= m[c];
    }
    return colour;
}

}  // namespace echo::importers
