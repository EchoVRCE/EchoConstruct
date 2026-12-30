#include <ui/project_assets.hpp>
#include <ui/names.hpp>
#include <ui/object_names.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <array>
#include <echo/foundation/work_counters.hpp>
#include <cmath>

#include <echo/codecs/collision_model.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/project.hpp>

namespace echo::ui {
namespace fs = std::filesystem;

namespace {

constexpr u64         kFnvOffset = 0xCBF29CE484222325ull;
constexpr u64         kFnvPrime = 0x100000001B3ull;
constexpr const char* kHeader = "emk2-imports\t1";
constexpr const char* kTextureHeader = "emk2-textures\t1";
constexpr const char* kLedgerHeader = "emk2-materials\t1";

u64 fnv(u64 h, const void* data, std::size_t n) {
    const auto* p = static_cast<const u8*>(data);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * kFnvPrime;
    return h;
}

template <class T>
u64 fnv_vector(u64 h, const std::vector<T>& v) {
    const u64 n = v.size();
    h = fnv(h, &n, sizeof n);
    return v.empty() ? h : fnv(h, v.data(), v.size() * sizeof(T));
}

template <class T>
std::size_t bytes_of(const std::vector<T>& v) { return v.size() * sizeof(T); }

std::size_t body_bytes(const model::Resource& r) {
    if (const auto* mesh = std::get_if<model::MeshBody>(&r.body)) {
        return bytes_of(mesh->positions) + bytes_of(mesh->normals) + bytes_of(mesh->tangents) + bytes_of(mesh->uv0)
               + bytes_of(mesh->uv1_lightmap) + bytes_of(mesh->colors_rgba8) + bytes_of(mesh->indices);
    }
    if (const auto* texture = std::get_if<model::TextureBody>(&r.body)) {
        std::size_t n = 0;
        for (const model::TextureMip& mip : texture->mips) n += mip.blocks.size();
        return n;
    }
    return 0;
}

// The project may come from somebody else: a file it names is looked for only when the user chose that file here, or
// when it came with the project.
struct NamedFiles {
    explicit NamedFiles(const fs::path& path) : project(path), from_this_pc(is_earlier_project(path)) {}

    template <class Source>
    void set(Source& source, fs::path named) const {
        const bool allowed = is_chosen_file(named) || lies_beside_project(project, named)
                             || (from_this_pc && named.is_absolute() && is_local_reference(named));
        (allowed ? source.file : source.not_chosen) = std::move(named);
    }

    const fs::path& project;
    bool            from_this_pc{};
};

i64 write_time_of(const fs::path& file, std::error_code& ec) {
    return static_cast<i64>(fs::last_write_time(file, ec).time_since_epoch().count());
}

// Written to a temporary beside `path`, then renamed over it; nothing to write removes the file.
template <class Write>
bool write_records(const fs::path& path, bool nothing, Write write) {
    std::error_code ignored;
    if (nothing) {
        fs::remove(path, ignored);
        return true;
    }
    fs::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        write(out);
        if (!out.flush()) {
            out.close();
            fs::remove(temp, ignored);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) fs::remove(temp, ignored);
    return !ec;
}

}  // namespace

std::optional<SourceStamp> peek_source(const fs::path& file) {
    std::error_code ec;
    SourceStamp stamp;
    stamp.size = static_cast<u64>(fs::file_size(file, ec));
    if (ec) return std::nullopt;
    stamp.write_time = write_time_of(file, ec);
    if (ec) return std::nullopt;
    return stamp;
}

std::optional<SourceStamp> stamp_source(const fs::path& file) {
    std::optional<SourceStamp> stamp = peek_source(file);
    if (!stamp) return std::nullopt;
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<char> chunk(1 << 20);
    u64 h = kFnvOffset;
    u64 read = 0;
    while (in) {
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        h = fnv(h, chunk.data(), got);
        read += got;
    }
    // Written to between the size check and the read: the caller sees a different file next time.
    stamp->size = read;
    stamp->hash = h;
    return stamp;
}

u64 geometry_hash(std::span<const model::MeshBody* const> parts) {
    u64 h = kFnvOffset;
    for (const model::MeshBody* part : parts) {
        h = fnv_vector(h, part->positions);
        h = fnv_vector(h, part->indices);
        h = fnv_vector(h, part->uv1_lightmap);
    }
    return h;
}

fs::path import_sources_path(const fs::path& project) {
    fs::path path = project;
    path += ".imports";
    return path;
}

namespace {

constexpr std::size_t kLightNumbers = 28;

std::string light_numbers(const importers::ImportedLight& light) {
    const model::LightFields& f = light.fields;
    const Trs& t = light.pose;
    const double numbers[kLightNumbers] = {
        static_cast<double>(f.kind), f.colour_linear.r, f.colour_linear.g, f.colour_linear.b, f.intensity, f.range, f.fade_range,
        f.cone_outer_deg, f.cone_inner_deg, f.spot_falloff, static_cast<double>(f.atten_exponent), f.offset_start,
        f.baked_shadow ? 1.0 : 0.0, f.live_shadow ? 1.0 : 0.0, f.sun ? 1.0 : 0.0, static_cast<double>(f.light_mask),
        f.volumetric_fog ? 1.0 : 0.0, f.light_shaft ? 1.0 : 0.0,
        t.rot.x, t.rot.y, t.rot.z, t.rot.w, t.pos.x, t.pos.y, t.pos.z, t.scale.x, t.scale.y, t.scale.z};
    std::string out;
    for (const double n : numbers) {
        char cell[32];
        std::snprintf(cell, sizeof cell, "%s%.9g", out.empty() ? "" : " ", n);
        out += cell;
    }
    return out;
}

std::optional<importers::ImportedLight> parse_light(const std::string& numbers, std::string name) {
    double n[kLightNumbers];
    const char* at = numbers.c_str();
    for (double& v : n) {
        char* end = nullptr;
        v = std::strtod(at, &end);
        if (end == at) return std::nullopt;
        at = end;
    }
    if (*at != '\0' || n[0] < 0 || n[0] > 2 || n[10] < 1 || n[10] > 3 || n[15] < 0 || n[15] > 4294967295.0) return std::nullopt;
    importers::ImportedLight light;
    light.name = std::move(name);
    model::LightFields& f = light.fields;
    f.kind = static_cast<LightKind>(static_cast<int>(n[0]));
    f.colour_linear = {static_cast<f32>(n[1]), static_cast<f32>(n[2]), static_cast<f32>(n[3])};
    f.intensity = static_cast<f32>(n[4]);
    f.range = static_cast<f32>(n[5]);
    f.fade_range = static_cast<f32>(n[6]);
    f.cone_outer_deg = static_cast<f32>(n[7]);
    f.cone_inner_deg = static_cast<f32>(n[8]);
    f.spot_falloff = static_cast<f32>(n[9]);
    f.atten_exponent = static_cast<u32>(n[10]);
    f.offset_start = static_cast<f32>(n[11]);
    f.baked_shadow = n[12] != 0;
    f.live_shadow = n[13] != 0;
    f.sun = n[14] != 0;
    f.light_mask = static_cast<u32>(n[15]);
    f.volumetric_fog = n[16] != 0;
    f.light_shaft = n[17] != 0;
    Trs& t = light.pose;
    t.rot = {static_cast<f32>(n[18]), static_cast<f32>(n[19]), static_cast<f32>(n[20]), static_cast<f32>(n[21])};
    t.pos = {static_cast<f32>(n[22]), static_cast<f32>(n[23]), static_cast<f32>(n[24])};
    t.scale = {static_cast<f32>(n[25]), static_cast<f32>(n[26]), static_cast<f32>(n[27])};
    return light;
}

std::vector<u64> hex_list(const std::string& cell) {
    std::vector<u64> out;
    for (std::size_t from = 0; from < cell.size();) {
        std::size_t comma = cell.find(',', from);
        if (comma == std::string::npos) comma = cell.size();
        out.push_back(std::strtoull(cell.substr(from, comma - from).c_str(), nullptr, 16));
        from = comma + 1;
    }
    return out;
}

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> cells;
    for (std::size_t at = 0;;) {
        const std::size_t tab = line.find('\t', at);
        cells.push_back(line.substr(at, tab == std::string::npos ? std::string::npos : tab - at));
        if (tab == std::string::npos) return cells;
        at = tab + 1;
    }
}

// A line that belongs to the record above it. A template that does not read back whole is dropped, never half kept.
void read_record_line(const std::string& line, ImportSource& s) {
    const std::vector<std::string> cells = split_tabs(line);
    if (cells[0] == "mat" && cells.size() == 3) {
        if (const u64 material = std::strtoull(cells[1].c_str(), nullptr, 16)) s.materials.emplace_back(material, cells[2]);
    } else if (cells[0] == "slots" && cells.size() == 3) {
        const unsigned long part = std::strtoul(cells[1].c_str(), nullptr, 10);
        if (part >= s.meshes.size()) return;
        if (s.slots.size() <= part) s.slots.resize(s.meshes.size());
        std::vector<u64>& of_part = s.slots[part];
        of_part.clear();
        for (std::size_t from = 0; from < cells[2].size();) {
            std::size_t comma = cells[2].find(',', from);
            if (comma == std::string::npos) comma = cells[2].size();
            of_part.push_back(std::strtoull(cells[2].substr(from, comma - from).c_str(), nullptr, 16));
            from = comma + 1;
        }
    } else if (cells[0] == "faces" && cells.size() == 5 && (cells[3] == "0" || cells[3] == "1")) {
        const auto part = static_cast<u32>(std::strtoul(cells[1].c_str(), nullptr, 10));
        const u64 material = std::strtoull(cells[2].c_str(), nullptr, 16);
        if (part >= s.meshes.size()) return;
        for (const u64 key : hex_list(cells[4])) s.faces.push_back({part, key, material, cells[3] == "1"});
    } else if (cells[0] == "auto" && cells.size() == 2) {
        s.auto_reimport = cells[1] == "1";
    } else if (cells[0] == "options" && cells.size() == 3) {
        s.origin.separate_objects = cells[1] == "1";
        s.origin.keep_lods = cells[2] == "1";
    } else if (cells[0] == "blockout" && cells.size() == 2) {
        if (std::optional<BlockoutParams> params = parse_blockout_params(cells[1])) {
            s.origin.blockout = *params;
            s.origin.file.clear();
            s.origin.not_chosen.clear();
        }
    } else if (cells[0] == "blockrev" && cells.size() == 3) {
        if (std::optional<BlockoutParams> params = parse_blockout_params(cells[2])) {
            s.blockout_revisions.emplace_back(std::strtoull(cells[1].c_str(), nullptr, 16), *params);
        }
    } else if (cells[0] == "place" && cells.size() == 2 && (cells[1] == "0" || cells[1] == "1")) {
        s.placement = PlacementTemplate{cells[1] == "1", {}, {}};
    } else if (cells[0] == "part" && cells.size() == 4 && s.placement) {
        PlacementPart part;
        const unsigned long preset = std::strtoul(cells[1].c_str(), nullptr, 10);
        part.collision.preset = preset <= static_cast<unsigned long>(codecs::CollisionPreset::Custom)
                                    ? static_cast<codecs::CollisionPreset>(preset) : codecs::CollisionPreset::BlockAll;
        part.collision.surface = std::strtoull(cells[2].c_str(), nullptr, 16);
        if (const std::size_t comma = cells[3].find(','); comma != std::string::npos) {
            part.row = importers::ShadersetRow{std::strtoull(cells[3].substr(0, comma).c_str(), nullptr, 16),
                                               std::strtoull(cells[3].substr(comma + 1).c_str(), nullptr, 16)};
        }
        s.placement->parts.push_back(part);
    } else if (cells[0] == "light" && cells.size() == 3 && s.placement) {
        if (std::optional<importers::ImportedLight> light = parse_light(cells[1], cells[2])) {
            s.placement->lights.push_back(std::move(*light));
        } else {
            s.placement.reset();
        }
    }
}

}  // namespace

// One record per line: name, scale, up (Z|Y), size, write time, content hash, geometry hash, the
// mesh names (comma separated, hex), and last the UTF-8 path, which may hold anything but a tab, so a
// record line has exactly eight tabs. A line with any other count belongs to the record above it:
// - "mat": a material's resource name (hex) and the file's material name;
// - "slots": a part's index, then the material resource name (hex) the file gave each of its submeshes, comma separated;
// - "auto": 1 when a change to the file reimports it without asking (the watcher chip's "Always");
// - "options": the import's Separate objects and Keep levels of detail, each 0|1;
// - "place": the placement template (movable 0|1), then one "part" line per mesh (collision preset, surface hex,
//   shaderset row as "shaderset,element" hex or "-") and one "light" line per light (28 numbers, then its name).
// Readers that predate a line kind skip it and keep the record.
ImportSources read_import_sources(const fs::path& project) {
    ImportSources sources;
    std::ifstream in(import_sources_path(project), std::ios::binary);
    if (!in) return sources;
    const NamedFiles named(project);
    std::string   line;
    if (!std::getline(in, line)) return sources;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != kHeader) return sources;
    bool last_kept = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (std::count(line.begin(), line.end(), '\t') != 8) {
            if (last_kept) read_record_line(line, sources.back());
            continue;
        }
        last_kept = false;
        std::vector<std::string> cells;
        std::size_t at = 0;
        for (std::size_t tab; cells.size() < 8 && (tab = line.find('\t', at)) != std::string::npos; at = tab + 1) {
            cells.push_back(line.substr(at, tab - at));
        }
        if (cells.size() != 8 || at >= line.size()) continue;
        ImportSource s;
        s.name = cells[0];
        char* end = nullptr;
        s.origin.scale = std::strtof(cells[1].c_str(), &end);
        if (cells[2] != "Z" && cells[2] != "Y") continue;
        s.origin.up = cells[2] == "Y" ? importers::UpAxis::Y : importers::UpAxis::Z;
        s.origin.stamp.size = std::strtoull(cells[3].c_str(), nullptr, 10);
        s.origin.stamp.write_time = std::strtoll(cells[4].c_str(), nullptr, 10);
        s.origin.stamp.hash = std::strtoull(cells[5].c_str(), nullptr, 16);
        s.geometry = std::strtoull(cells[6].c_str(), nullptr, 16);
        for (std::size_t from = 0; from < cells[7].size();) {
            std::size_t comma = cells[7].find(',', from);
            if (comma == std::string::npos) comma = cells[7].size();
            if (const u64 mesh = std::strtoull(cells[7].substr(from, comma - from).c_str(), nullptr, 16)) s.meshes.push_back(mesh);
            from = comma + 1;
        }
        const std::string path = line.substr(at);
        named.set(s.origin, path_from_utf8(path));   // never throws: a sent project may hold any bytes
        // A record may have no meshes: a kit file's model is registered before anything of it is placed.
        if (s.name.empty() || !(s.origin.scale > 0.f)) continue;
        sources.push_back(std::move(s));
        last_kept = true;
    }
    for (ImportSource& s : sources) {
        if (s.placement && s.placement->parts.size() != s.meshes.size()) s.placement.reset();
    }
    return sources;
}

bool write_import_sources(const fs::path& project, const ImportSources& sources) {
    std::vector<fs::path> chosen;
    for (const ImportSource& s : sources) chosen.push_back(s.origin.file);
    note_chosen_files(chosen);
    return write_records(import_sources_path(project), sources.empty(), [&](std::ofstream& out) {
        out << kHeader << '\n';
        for (const ImportSource& s : sources) {
            char numbers[160];
            std::snprintf(numbers, sizeof numbers, "%.9g\t%s\t%llu\t%lld\t%016llX\t%016llX\t", static_cast<double>(s.origin.scale),
                          s.origin.up == importers::UpAxis::Y ? "Y" : "Z", static_cast<unsigned long long>(s.origin.stamp.size),
                          static_cast<long long>(s.origin.stamp.write_time), static_cast<unsigned long long>(s.origin.stamp.hash),
                          static_cast<unsigned long long>(s.geometry));
            out << s.name << '\t' << numbers;
            for (std::size_t i = 0; i < s.meshes.size(); ++i) {
                char mesh[24];
                std::snprintf(mesh, sizeof mesh, "%s%016llX", i ? "," : "", static_cast<unsigned long long>(s.meshes[i]));
                out << mesh;
            }
            // A blockout has no file; the path cell may not be empty, and its "blockout" line clears it again.
            const std::u8string file = s.origin.blockout ? std::u8string(u8"<blockout>") : s.origin.named_file().u8string();
            out << '\t' << std::string(file.begin(), file.end()) << '\n';
            if (s.origin.blockout) out << "blockout\t" << write_blockout_params(*s.origin.blockout) << '\n';
            for (const auto& [geometry, params] : s.blockout_revisions) {
                char key[24];
                std::snprintf(key, sizeof key, "%016llX", static_cast<unsigned long long>(geometry));
                out << "blockrev\t" << key << '\t' << write_blockout_params(params) << '\n';
            }
            for (const auto& [material, source_name] : s.materials) {
                std::string name = source_name;
                std::replace_if(name.begin(), name.end(), [](char c) { return c == '\t' || c == '\r' || c == '\n'; }, ' ');
                char key[24];
                std::snprintf(key, sizeof key, "%016llX", static_cast<unsigned long long>(material));
                out << "mat\t" << key << '\t' << name << '\n';
            }
            for (std::size_t part = 0; part < s.slots.size(); ++part) {
                out << "slots\t" << part << '\t';
                for (std::size_t i = 0; i < s.slots[part].size(); ++i) {
                    char key[24];
                    std::snprintf(key, sizeof key, "%s%016llX", i ? "," : "", static_cast<unsigned long long>(s.slots[part][i]));
                    out << key;
                }
                out << '\n';
            }
            for (std::size_t at = 0; at < s.faces.size();) {
                const FaceOverride& head = s.faces[at];
                char cells[64];
                std::snprintf(cells, sizeof cells, "faces\t%u\t%016llX\t%c\t", head.part, static_cast<unsigned long long>(head.material),
                              head.back_face ? '1' : '0');
                out << cells;
                std::size_t end = at;
                while (end < s.faces.size() && s.faces[end].part == head.part && s.faces[end].material == head.material
                       && s.faces[end].back_face == head.back_face) ++end;
                for (std::size_t k = at; k < end; ++k) {
                    std::snprintf(cells, sizeof cells, "%s%016llX", k == at ? "" : ",", static_cast<unsigned long long>(s.faces[k].triangle_key));
                    out << cells;
                }
                at = end;
                out << '\n';
            }
            if (s.auto_reimport && !perf::mutant("watch6_drop_always")) out << "auto\t1\n";
            if (s.origin.separate_objects || s.origin.keep_lods) {
                out << "options\t" << (s.origin.separate_objects ? '1' : '0') << '\t' << (s.origin.keep_lods ? '1' : '0') << '\n';
            }
            if (!s.placement) continue;
            out << "place\t" << (s.placement->movable ? '1' : '0') << '\n';
            for (const PlacementPart& part : s.placement->parts) {
                char cells[96];
                std::snprintf(cells, sizeof cells, "part\t%u\t%016llX\t", static_cast<unsigned>(part.collision.preset),
                              static_cast<unsigned long long>(part.collision.surface));
                out << cells;
                if (part.row) {
                    std::snprintf(cells, sizeof cells, "%016llX,%016llX", static_cast<unsigned long long>(part.row->shaderset),
                                  static_cast<unsigned long long>(part.row->element));
                    out << cells << '\n';
                } else {
                    out << "-\n";
                }
            }
            for (const importers::ImportedLight& light : s.placement->lights) {
                std::string name = light.name;
                std::replace_if(name.begin(), name.end(), [](char c) { return c == '\t' || c == '\r' || c == '\n'; }, ' ');
                out << "light\t" << light_numbers(light) << '\t' << name << '\n';
            }
        }
    });
}

u64 import_source_id(std::string_view name) noexcept {
    u64 h = 1469598103934665603ull;
    for (const char ch : name) h = (h ^ static_cast<u8>(ch)) * 1099511628211ull;
    return h == 0 ? 1 : h;   // 0 is the watcher's "this folder cannot be watched"
}

const ImportSource* find_import_source(const ImportSources& sources, u64 id) noexcept {
    for (const ImportSource& s : sources) {
        if (import_source_id(s.name) == id) return &s;
    }
    return nullptr;
}

u64 triangle_key(const Vec3& a, const Vec3& b, const Vec3& c) {
    // 1/1024 of a unit absorbs a re-export's float noise.
    const auto quantized = [](const Vec3& p) {
        return std::array<i64, 3>{std::llround(p.x * 1024.0), std::llround(p.y * 1024.0), std::llround(p.z * 1024.0)};
    };
    std::array<std::array<i64, 3>, 3> corners{quantized(a), quantized(b), quantized(c)};
    u8 odd = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i + 1 < 3 - pass; ++i) {
            if (corners[i + 1] < corners[i]) {
                std::swap(corners[i], corners[i + 1]);
                odd ^= 1;
            }
        }
    }
    return fnv(fnv(kFnvOffset, corners.data(), sizeof corners), &odd, 1);
}

fs::path material_ledger_path(const fs::path& project) {
    fs::path path = project;
    path += ".material_list";
    return path;
}

MaterialLedger read_material_ledger(const fs::path& project) {
    MaterialLedger ledger;
    // Older editors kept it in the file the material layers have, and only one of the two survived a save.
    std::error_code ec;
    const fs::path  own = material_ledger_path(project);
    std::ifstream   in(fs::exists(own, ec) ? own : fs::path(project) += ".materials", std::ios::binary);
    std::string     line;
    if (!std::getline(in, line)) return ledger;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != kLedgerHeader) return ledger;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> cells = split_tabs(line);
        if (cells.size() != 5 || cells[0] != "custom" || (cells[3] != "0" && cells[3] != "1")) continue;
        const u64 key = std::strtoull(cells[1].c_str(), nullptr, 16);
        if (key == 0) continue;
        ledger.push_back({key, std::strtoull(cells[2].c_str(), nullptr, 16), std::move(cells[4]), cells[3] == "1"});
    }
    std::ranges::sort(ledger, {}, &LedgerEntry::key);
    const auto [first, last] = std::ranges::unique(ledger, {}, &LedgerEntry::key);
    ledger.erase(first, last);
    return ledger;
}

bool write_material_ledger(const fs::path& project, const MaterialLedger& ledger) {
    return write_records(material_ledger_path(project), ledger.empty(), [&](std::ofstream& out) {
        out << kLedgerHeader << '\n';
        for (const LedgerEntry& e : ledger) {
            std::string label = e.label;
            std::replace_if(label.begin(), label.end(), [](char c) { return c == '\t' || c == '\r' || c == '\n'; }, ' ');
            char cells[64];
            std::snprintf(cells, sizeof cells, "custom\t%016llX\t%016llX\t%c\t", static_cast<unsigned long long>(e.key),
                          static_cast<unsigned long long>(e.base), e.deleted ? '1' : '0');
            out << cells << label << '\n';
        }
    });
}

MaterialLedger updated_ledger(const MaterialLedger& before, const model::Document& doc) {
    MaterialLedger after;
    for (const model::Resource& r : doc.resources) {
        const auto* edit = std::get_if<model::MaterialEditBody>(&r.body);
        if (edit != nullptr && edit->label) after.push_back({static_cast<u64>(r.name), static_cast<u64>(edit->base), *edit->label, false});
    }
    std::ranges::sort(after, {}, &LedgerEntry::key);
    const std::size_t live = after.size();
    if (perf::mutant("ledger_no_tombstone")) return after;
    for (const LedgerEntry& e : before) {
        if (!std::ranges::binary_search(after.begin(), after.begin() + static_cast<std::ptrdiff_t>(live), e.key, {}, &LedgerEntry::key)) after.push_back({e.key, e.base, e.label, true});
    }
    std::ranges::sort(after, {}, &LedgerEntry::key);
    return after;
}

const LedgerEntry* find_ledger_entry(const MaterialLedger& ledger, u64 key) {
    const auto at = std::ranges::lower_bound(ledger, key, {}, &LedgerEntry::key);
    return at != ledger.end() && at->key == key ? &*at : nullptr;
}

u64 texture_body_hash(const model::TextureBody& body) {
    u64 h = fnv(kFnvOffset, &body.dxgi_format, sizeof body.dxgi_format);
    for (const model::TextureMip& mip : body.mips) {
        h = fnv(h, &mip.width, sizeof mip.width);
        h = fnv(h, &mip.height, sizeof mip.height);
        h = fnv_vector(h, mip.blocks);
    }
    return h;
}

fs::path texture_sources_path(const fs::path& project) {
    fs::path path = project;
    path += ".textures";
    return path;
}

// One record per line: texture name, size, write time, content hash, body hash, and last the UTF-8 path.
TextureSources read_texture_sources(const fs::path& project) {
    TextureSources sources;
    std::ifstream in(texture_sources_path(project), std::ios::binary);
    if (!in) return sources;
    const NamedFiles named(project);
    std::string   line;
    if (!std::getline(in, line)) return sources;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != kTextureHeader) return sources;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> cells;
        std::size_t at = 0;
        for (std::size_t tab; cells.size() < 5 && (tab = line.find('\t', at)) != std::string::npos; at = tab + 1) {
            cells.push_back(line.substr(at, tab - at));
        }
        if (cells.size() != 5 || at >= line.size()) continue;
        TextureSource s;
        s.texture = std::strtoull(cells[0].c_str(), nullptr, 16);
        s.stamp.size = std::strtoull(cells[1].c_str(), nullptr, 10);
        s.stamp.write_time = std::strtoll(cells[2].c_str(), nullptr, 10);
        s.stamp.hash = std::strtoull(cells[3].c_str(), nullptr, 16);
        s.body = std::strtoull(cells[4].c_str(), nullptr, 16);
        const std::string path = line.substr(at);
        named.set(s, path_from_utf8(path));
        if (s.texture != 0) sources.push_back(std::move(s));
    }
    return sources;
}

std::vector<fs::path> files_to_ask_about(const fs::path& project) {
    if (files_were_declined(project)) return {};
    std::vector<fs::path> named;
    for (ImportSource& s : read_import_sources(project)) named.push_back(std::move(s.origin.not_chosen));
    for (TextureSource& s : read_texture_sources(project)) named.push_back(std::move(s.not_chosen));
    if (Result<model::CarriedSet> level = persist::read_carried(project); level.has_value()) {
        for (const model::CarriedFile& f : level.value().files) named.push_back(path_from_utf8(f.not_read_from));
    }
    // A sent project mostly names files of its maker's computer: nothing to ask about.
    std::erase_if(named, [](const fs::path& file) {
        std::error_code ec;
        return !file.is_absolute() || !is_local_reference(file) || !fs::is_regular_file(file, ec);
    });
    std::ranges::sort(named);
    named.erase(std::ranges::unique(named).begin(), named.end());
    return named;
}

bool write_texture_sources(const fs::path& project, const TextureSources& sources) {
    std::vector<fs::path> chosen;
    for (const TextureSource& s : sources) chosen.push_back(s.file);
    note_chosen_files(chosen);
    return write_records(texture_sources_path(project), sources.empty(), [&](std::ofstream& out) {
        out << kTextureHeader << '\n';
        for (const TextureSource& s : sources) {
            char numbers[128];
            std::snprintf(numbers, sizeof numbers, "%016llX\t%llu\t%lld\t%016llX\t%016llX\t", static_cast<unsigned long long>(s.texture),
                          static_cast<unsigned long long>(s.stamp.size), static_cast<long long>(s.stamp.write_time),
                          static_cast<unsigned long long>(s.stamp.hash), static_cast<unsigned long long>(s.body));
            const std::u8string file = s.named_file().u8string();
            out << numbers << std::string(file.begin(), file.end()) << '\n';
        }
    });
}

SourceState texture_source_state(const TextureSource& source, const model::TextureBody* current,
                                 std::optional<SourceStamp> (*stat)(const fs::path&)) {
    const std::optional<SourceStamp> now = source.file.empty() ? std::nullopt : stat(source.file);
    if (!now) return SourceState::Missing;
    if (now->size != source.stamp.size || now->write_time != source.stamp.write_time) return SourceState::Changed;
    if (current == nullptr || texture_body_hash(*current) != source.body) return SourceState::NotCurrent;
    return SourceState::Current;
}

void note_blockout_revision(ImportSource& s) {
    if (!s.origin.blockout) return;
    std::erase_if(s.blockout_revisions, [&](const auto& r) { return r.first == s.geometry; });
    s.blockout_revisions.emplace_back(s.geometry, *s.origin.blockout);
    constexpr std::size_t kKept = 64;
    if (s.blockout_revisions.size() > kKept) {
        s.blockout_revisions.erase(s.blockout_revisions.begin(), s.blockout_revisions.end() - static_cast<std::ptrdiff_t>(kKept));
    }
}

std::optional<BlockoutParams> blockout_params_now(const model::Document& doc, const ImportSource& s) {
    if (!s.origin.blockout) return std::nullopt;
    std::vector<const model::MeshBody*> bodies;
    for (const u64 name : s.meshes) {
        const auto r = std::ranges::find_if(doc.resources, [&](const model::Resource& res) {
            return res.kind == model::ResourceKind::Mesh && static_cast<u64>(res.name) == name;
        });
        const auto* body = r != doc.resources.end() ? std::get_if<model::MeshBody>(&r->body) : nullptr;
        if (body == nullptr) return std::nullopt;
        bodies.push_back(body);
    }
    const u64 now = geometry_hash(bodies);
    for (auto r = s.blockout_revisions.rbegin(); r != s.blockout_revisions.rend(); ++r) {
        if (r->first == now) return r->second;
    }
    return std::nullopt;
}

std::vector<AssetRow> list_project_assets(const model::Document& doc, const ImportSources& sources,
                                          std::optional<SourceStamp> (*stat)(const fs::path&)) {
    std::unordered_map<u64, const model::Resource*> mesh_named;
    std::unordered_map<u32, const model::Resource*> by_id;
    for (const model::Resource& r : doc.resources) {
        by_id.emplace(static_cast<u32>(r.id), &r);
        if (r.kind == model::ResourceKind::Mesh && std::holds_alternative<model::MeshBody>(r.body)) {
            mesh_named.emplace(static_cast<u64>(r.name), &r);
        }
    }
    std::unordered_map<u64, std::vector<const model::Actor*>> drawn_by;
    for (const model::Actor& a : doc.actors) {
        if (const std::optional<u64> m = importers::static_model_of(a)) drawn_by[*m].push_back(&a);
    }

    std::vector<AssetRow> rows;
    std::unordered_set<u64> listed;
    const auto fill = [&](AssetRow& row, std::span<const u64> meshes) {
        std::unordered_set<u32> materials, textures;
        std::vector<const model::MeshBody*> bodies;
        for (u64 name : meshes) {
            const auto found = mesh_named.find(name);
            if (found == mesh_named.end()) continue;
            listed.insert(name);
            const model::Resource& r = *found->second;
            const auto& mesh = std::get<model::MeshBody>(r.body);
            bodies.push_back(&mesh);
            row.meshes.push_back(r.id);
            row.vertices += mesh.positions.size();
            row.triangles += mesh.indices.size() / 3;
            row.bytes += body_bytes(r);
            if (!mesh.uv1_lightmap.empty() && mesh.uv1_lightmap.size() == mesh.positions.size()) ++row.lightmap_uv_parts;
            for (const model::MeshSubmesh& sm : mesh.submeshes) {
                const auto m = by_id.find(static_cast<u32>(sm.material));
                if (m == by_id.end() || !materials.insert(static_cast<u32>(sm.material)).second) continue;
                row.materials.push_back(sm.material);
                if (const auto* material = std::get_if<model::MaterialBody>(&m->second->body)) {
                    for (const model::TextureBinding& b : material->bindings) {
                        const auto t = by_id.find(static_cast<u32>(b.texture));
                        if (t == by_id.end() || !textures.insert(static_cast<u32>(b.texture)).second) continue;
                        row.textures.push_back(b.texture);
                        row.bytes += body_bytes(*t->second);
                    }
                }
            }
            if (const auto users = drawn_by.find(name); users != drawn_by.end()) {
                row.placements += users->second.size();
                for (const model::Actor* a : users->second) {
                    for (const model::ComponentInstance& comp : a->components) {
                        const std::optional<codecs::ImportedCollision> c = codecs::imported_collision_of(comp);
                        if (c && c->preset == codecs::CollisionPreset::None) ++row.collision_none;
                    }
                }
            }
        }
        row.unused = row.placements == 0;
        return bodies;
    };

    for (const ImportSource& source : sources) {
        AssetRow row;
        row.name = source.name;
        row.source = &source;
        const std::vector<const model::MeshBody*> bodies = fill(row, source.meshes);
        if (row.meshes.empty()) continue;
        if (source.origin.blockout) {
            row.state = blockout_params_now(doc, source) ? SourceState::Current : SourceState::NotCurrent;
            rows.push_back(std::move(row));
            continue;
        }
        const std::optional<SourceStamp> now = source.origin.file.empty() ? std::nullopt : stat(source.origin.file);
        if (!now) {
            row.state = SourceState::Missing;
        } else if (now->size != source.origin.stamp.size || now->write_time != source.origin.stamp.write_time) {
            row.state = SourceState::Changed;
        } else if (bodies.size() != source.meshes.size() || geometry_hash(bodies) != source.geometry) {
            row.state = SourceState::NotCurrent;
        } else {
            row.state = SourceState::Current;
        }
        rows.push_back(std::move(row));
    }
    const DisplayRefs refs = display_refs();
    const NameTable   no_names;
    const NameTable&  names = refs.names ? *refs.names : no_names;
    for (const model::Resource& r : doc.resources) {
        const u64 name = static_cast<u64>(r.name);
        if (!mesh_named.contains(name) || listed.contains(name)) continue;
        AssetRow row;
        row.name = plain_object_name(display_symbol(names, &doc, name));
        fill(row, std::span<const u64>(&name, 1));
        rows.push_back(std::move(row));
    }
    return rows;
}

}  // namespace echo::ui
