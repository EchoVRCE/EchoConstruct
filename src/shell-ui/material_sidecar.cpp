#include "material_sidecar.hpp"

#include <ui/project_assets.hpp>

#include <echo/document-model/command_stack.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/outside_name.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>

namespace echo::ui {
namespace {
std::atomic<u64> g_body_hashes{0};
}  // namespace

u64 recipe_body_hash_computations() noexcept { return g_body_hashes.load(std::memory_order_relaxed); }

namespace mated {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kHeader = "echo-materials\t1";

struct Table {
    std::mutex mutex;
    std::unordered_map<const EditorController*, std::unique_ptr<MaterialSidecar>> by_controller;
};
Table& table() {
    static Table t;
    return t;
}


std::optional<u64> parse_hex(std::string_view s) {
    u64 v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::vector<std::string_view> cells_of(std::string_view line) {
    std::vector<std::string_view> cells;
    for (std::size_t at = 0;;) {
        const std::size_t tab = line.find('\t', at);
        cells.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return cells;
        at = tab + 1;
    }
}

// Empty text: no parts. "default=" has two, the second empty: a layer over a slot without a picture is saved so.
std::vector<std::string_view> split(std::string_view text, char sep) {
    std::vector<std::string_view> parts;
    if (text.empty()) return parts;
    for (;;) {
        const std::size_t at = text.find(sep);
        parts.push_back(text.substr(0, at));
        if (at == std::string_view::npos) break;
        text.remove_prefix(at + 1);
    }
    return parts;
}

std::string uv_text(const UvTransform& t) {
    char text[160];
    std::snprintf(text, sizeof text, "%.9g %.9g %.9g %.9g %.9g %.9g", t.tile_u, t.tile_v, t.offset_u, t.offset_v, t.rotation_deg, t.scroll);
    return text;
}

std::optional<UvTransform> parse_uv(std::string_view s) {
    UvTransform t;
    std::istringstream in{std::string(s)};
    if (!(in >> t.tile_u >> t.tile_v >> t.offset_u >> t.offset_v >> t.rotation_deg >> t.scroll)) return std::nullopt;
    return t;
}

const model::Resource* named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

std::optional<MaterialSidecar> parse(std::istream& in) {
    MaterialSidecar s;
    std::string     line;
    if (!std::getline(in, line)) return std::nullopt;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != kHeader) return std::nullopt;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const std::vector<std::string_view> c = cells_of(line);
        if (c[0] == "R" && c.size() == 4) {
            const std::optional<u64> texture = parse_hex(c[1]), body = parse_hex(c[2]);
            Result<importers::TextureRecipe> recipe = importers::recipe_from_json(c[3]);
            if (!texture || !body || !recipe.has_value()) return std::nullopt;
            s.recipes.push_back({*texture, *body, std::move(recipe.value()), std::string(c[3])});
        } else if (c[0] == "U" && c.size() == 6) {
            const std::optional<u64> mesh = parse_hex(c[1]), uv0 = parse_hex(c[3]), material = parse_hex(c[4]);
            u32 part = 0;
            const auto [end, ec] = std::from_chars(c[2].data(), c[2].data() + c[2].size(), part);
            const std::optional<UvTransform> applied = parse_uv(c[5]);
            if (!mesh || !uv0 || !material || ec != std::errc{} || !applied) return std::nullopt;
            s.mesh_uv.push_back({*mesh, part, *uv0, *applied, *material});
        } else if (c[0] == "O" && c.size() == 3) {
            const std::optional<u64> material = parse_hex(c[1]);
            if (!material || c[2].empty()) return std::nullopt;
            s.overrides.push_back({*material, std::string(c[2])});
        } else if (c[0] == "L" && c.size() == 5) {
            const std::optional<u64> material = parse_hex(c[1]);
            if (!material) return std::nullopt;
            LayerRecord record{*material, {}, {}, std::string(c[4])};
            for (const std::string_view made : split(c[2], '|')) {
                const std::vector<std::string_view> f = split(made, '=');
                const std::optional<u64> input = f.size() == 2 ? parse_hex(f[0]) : std::nullopt;
                const std::optional<u64> hash = f.size() == 2 ? parse_hex(f[1]) : std::nullopt;
                if (!input || !hash) return std::nullopt;
                record.made.emplace_back(*input, *hash);
            }
            for (const std::string_view base : split(c[3], '|')) {
                const std::vector<std::string_view> f = split(base, '=');
                const std::optional<u64> input = f.size() == 3 ? parse_hex(f[0]) : std::nullopt;
                if (!input || f[1].empty()) return std::nullopt;
                record.bases.push_back({*input, model::parse_socket_id(f[1]), std::string(f[2]), nullptr});
            }
            s.layers.push_back(std::move(record));
        } else if (c[0] == "L" && c.size() == 4) {
            const std::optional<u64> material = parse_hex(c[1]), groups = parse_hex(c[2]);
            const std::optional<UvTransform> uv = parse_uv(c[3]);
            if (!material || !groups || !uv) return std::nullopt;
            s.linked_uv.push_back({*material, *groups, *uv});
        } else if (c[0] == "X" && c.size() == 3) {
            const std::optional<u64> material = parse_hex(c[1]);
            const std::optional<UvTransform> uv = parse_uv(c[2]);
            if (!material || !uv) return std::nullopt;
            s.unused_uv.emplace_back(*material, *uv);
        } else {
            return std::nullopt;
        }
    }
    return s;
}

// `<project>.file_pictures`: a file of its own, because editors before it refuse a `.materials` with a line they don't know.
constexpr const char* kFileMapsHeader = "emk2-file-pictures\t1";

fs::path file_maps_path(const fs::path& project) {
    fs::path p = project;
    p += ".file_pictures";
    return p;
}

// A line that doesn't read is left out: Reset then asks for a re-import.
std::vector<FileMapRecord> read_file_maps(const fs::path& project) {
    std::vector<FileMapRecord> maps;
    std::ifstream in(file_maps_path(project), std::ios::binary);
    std::string   line;
    if (!std::getline(in, line) || line != kFileMapsHeader) return maps;
    while (std::getline(in, line)) {
        const std::vector<std::string_view> c = cells_of(line);
        if (c.size() != 3) continue;
        const std::optional<u64> material = parse_hex(c[0]), input = parse_hex(c[1]), texture = parse_hex(c[2]);
        if (material && input && texture) maps.push_back({*material, *input, *texture});
    }
    return maps;
}

bool write_file_maps(const fs::path& project, const std::vector<FileMapRecord>& maps) {
    const fs::path  path = file_maps_path(project);
    std::error_code ec;
    if (maps.empty()) {
        fs::remove(path, ec);
        return true;
    }
    fs::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << kFileMapsHeader << '\n';
        for (const FileMapRecord& m : maps)
            out << foundation::HexKey(m.material) << '\t' << foundation::HexKey(m.input) << '\t' << foundation::HexKey(m.texture) << '\n';
        if (!out.flush()) {
            out.close();
            fs::remove(temp, ec);
            return false;
        }
    }
    fs::rename(temp, path, ec);
    if (ec) fs::remove(temp, ec);
    return !ec;
}

fs::path untitled_store() { return fs::temp_directory_path() / "EchoConstruct" / "materials-untitled" / "src"; }

}  // namespace

MaterialSidecar& sidecar(const EditorController& c) {
    Table&            t = table();
    const std::lock_guard lock(t.mutex);
    std::unique_ptr<MaterialSidecar>& s = t.by_controller[&c];
    if (!s) s = std::make_unique<MaterialSidecar>();
    return *s;
}

void reset_sidecar(const EditorController& c) { sidecar(c) = MaterialSidecar{}; }

fs::path sidecar_path(const fs::path& project) {
    fs::path p = project;
    p += ".materials";
    return p;
}

fs::path store_folder(const fs::path& project) {
    fs::path p = project;
    p += ".materials.d";
    return p;
}

fs::path source_store(const fs::path& project) { return project.empty() ? untitled_store() : store_folder(project) / "src"; }

void read_sidecar(const EditorController& c, const fs::path& project) {
    MaterialSidecar& s = sidecar(c);
    s = MaterialSidecar{};
    s.file_maps = read_file_maps(project);
    const fs::path path = sidecar_path(project);
    std::error_code ec;
    if (!fs::exists(path, ec)) return;
    std::ifstream in(path, std::ios::binary);
    if (std::optional<MaterialSidecar> read = in ? parse(in) : std::nullopt) {
        read->file_maps = std::move(s.file_maps);
        s = std::move(*read);
        return;
    }
    in.clear();
    in.seekg(0);
    s.unread.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (s.unread.starts_with("emk2-materials\t")) {   // 0.2.1 kept its list of own materials here: read_material_ledger has it
        s.unread.clear();
        return;
    }
    s.notes.push_back({Severity::Info, "MAT.RECIPE.SIDECAR",
                       "Material layers could not be read from " + echo::path_utf8(path) + "; maps stay as they are.", {}, {}});
}

bool write_sidecar(const EditorController& c, const fs::path& project) { return write_sidecar(c, project, project); }

bool write_sidecar(const EditorController& c, const fs::path& project, const fs::path& store_owner) {
    MaterialSidecar& s = sidecar(c);
    // The newest kRecordsPerTexture per texture name survive; undo can bring back any of them.
    std::unordered_map<u64, std::size_t> seen;
    std::vector<const RecipeRecord*>     kept;
    for (auto r = s.recipes.rbegin(); r != s.recipes.rend(); ++r)
        if (++seen[r->texture] <= kRecordsPerTexture) kept.push_back(&*r);
    std::reverse(kept.begin(), kept.end());

    std::error_code ec;
    const fs::path  from = untitled_store(), to = source_store(store_owner);
    std::vector<fs::path> untitled_files;
    if (from != to) {
        for (const RecipeRecord* r : kept) {
            for (const std::string& sha : importers::recipe_images(r->recipe)) {
                for (const fs::directory_entry& e : fs::directory_iterator(from, ec))
                    if (echo::path_utf8(e.path().stem()) == sha) untitled_files.push_back(e.path());
            }
        }
        for (const LayerRecord& l : s.layers) {
            for (const LayerBaseRecord& base : l.bases) {
                if (!is_plain_file_name(base.sha)) continue;
                const fs::path file = from / (base.sha + ".ectex");
                if (fs::exists(file, ec)) untitled_files.push_back(file);
            }
        }
    }
    std::ranges::sort(untitled_files);
    untitled_files.erase(std::ranges::unique(untitled_files).begin(), untitled_files.end());
    if (!g_mutant_first_save_in_place) {
        land_store_sources(untitled_files, store_owner);
    } else {
        for (const fs::path& file : untitled_files) {
            if (fs::exists(to / file.filename(), ec)) continue;
            fs::create_directories(to, ec);
            fs::copy_file(file, to / file.filename(), fs::copy_options::skip_existing, ec);
        }
    }

    if (!write_file_maps(project, s.file_maps)) return false;
    const fs::path path = sidecar_path(project);
    if (kept.empty() && s.mesh_uv.empty() && s.overrides.empty() && s.linked_uv.empty() && s.unused_uv.empty() && s.layers.empty()) {
        if (!s.unread.empty()) return static_cast<bool>(std::ofstream(path, std::ios::binary | std::ios::trunc).write(s.unread.data(), static_cast<std::streamsize>(s.unread.size())).flush());
        fs::remove(path, ec);
        return true;
    }
    fs::path temp = path;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << kHeader << '\n';
        for (const RecipeRecord* r : kept) out << "R\t" << foundation::HexKey(r->texture) << '\t' << foundation::HexKey(r->body) << '\t' << r->json << '\n';
        for (const MeshUvRecord& m : s.mesh_uv)
            out << "U\t" << foundation::HexKey(m.mesh) << '\t' << m.part << '\t' << foundation::HexKey(m.uv0) << '\t' << foundation::HexKey(m.material) << '\t' << uv_text(m.applied) << '\n';
        for (const UvOverride& o : s.overrides) out << "O\t" << foundation::HexKey(o.material) << '\t' << o.prefix << '\n';
        for (const LinkedUvRecord& l : s.linked_uv) out << "L\t" << foundation::HexKey(l.material) << '\t' << foundation::HexKey(l.groups) << '\t' << uv_text(l.linked) << '\n';
        for (const auto& [material, uv] : s.unused_uv) out << "X\t" << foundation::HexKey(material) << '\t' << uv_text(uv) << '\n';
        for (const LayerRecord& l : s.layers) {
            out << "L\t" << foundation::HexKey(l.material) << '\t';
            for (std::size_t i = 0; i < l.made.size(); ++i) out << (i ? "|" : "") << foundation::HexKey(l.made[i].first) << '=' << foundation::HexKey(l.made[i].second);
            out << '\t';
            for (std::size_t i = 0; i < l.bases.size(); ++i) {
                out << (i ? "|" : "") << foundation::HexKey(l.bases[i].input) << '=';
                if (l.bases[i].binding) out << *l.bases[i].binding;
                else out << "default";
                out << '=' << l.bases[i].sha;
            }
            out << '\t' << l.stack << '\n';
        }
        if (!out.flush()) {
            out.close();
            fs::remove(temp, ec);
            return false;
        }
    }
    fs::rename(temp, path, ec);
    if (ec) fs::remove(temp, ec);
    return !ec;
}

const model::Resource* slot_texture(const EditorController& c, const codecs::MaterialRef& ref, Symbol64 input) {
    const model::Document& doc = c.document();
    const model::Resource* material = ref.document ? model::find_resource(doc, *ref.document) : named(doc, model::ResourceKind::MaterialEdit, ref.stock);
    if (material == nullptr) return nullptr;
    const std::vector<model::TextureBinding>* bindings = nullptr;
    if (const auto* edit = std::get_if<model::MaterialEditBody>(&material->body)) bindings = &edit->textures;
    else if (const auto* body = std::get_if<model::MaterialBody>(&material->body)) bindings = &body->bindings;
    if (bindings == nullptr) return nullptr;
    for (const model::TextureBinding& b : *bindings)
        if (b.input_name == input) return model::find_resource(doc, b.texture);
    return nullptr;
}

const FileMapRecord* file_map(const EditorController& c, u64 material, Symbol64 input) {
    const std::vector<FileMapRecord>& maps = sidecar(c).file_maps;
    const auto at = std::ranges::find_if(maps, [&](const FileMapRecord& m) { return m.material == material && m.input == static_cast<u64>(input); });
    return at != maps.end() ? &*at : nullptr;
}

void remember_file_map(const EditorController& c, u64 material, Symbol64 input, u64 texture) {
    std::vector<FileMapRecord>& maps = sidecar(c).file_maps;
    std::erase_if(maps, [&](const FileMapRecord& m) { return m.material == material && m.input == static_cast<u64>(input); });
    maps.push_back({material, static_cast<u64>(input), texture});
}

namespace {
constexpr u64 kNoLiveStack = ~u64{0};

// Without a live index (a stack before its first command, as right after an open) the key falls back to the
// controller's edit revision, which bumps on every published change, plus the body's own bytes.
MaterialSidecar::CachedHash hash_key(const EditorController& c, const model::Resource& texture, const model::TextureBody& body) {
    const void* blocks = body.mips.empty() ? nullptr : static_cast<const void*>(body.mips.front().blocks.data());
    if (const std::optional<model::LiveGeneration> gen = model::live_resource_generation(c.document(), {model::ResourceKind::Texture, texture.name}))
        return {gen->stack, gen->generation, 0, blocks};
    return {kNoLiveStack, c.edit_revision(), 0, blocks};
}
}  // namespace

u64 cached_body_hash(const EditorController& c, const model::Resource& texture) {
    const auto* body = std::get_if<model::TextureBody>(&texture.body);
    if (body == nullptr) return 0;
    const u64 name = static_cast<u64>(texture.name);
    MaterialSidecar::CachedHash key = hash_key(c, texture, *body);
    MaterialSidecar& s = sidecar(c);
    if (!g_mutant_recipe_hash_per_poll) {
        if (const auto hit = s.body_hashes.find(name);
            hit != s.body_hashes.end() && hit->second.stack == key.stack && hit->second.generation == key.generation && hit->second.blocks == key.blocks) {
            return hit->second.hash;
        }
    }
    g_body_hashes.fetch_add(1, std::memory_order_relaxed);
    key.hash = texture_body_hash(*body);
    s.body_hashes[name] = key;
    return key.hash;
}

void remember_body_hash(const EditorController& c, const model::Resource& texture, u64 hash) {
    const auto* body = std::get_if<model::TextureBody>(&texture.body);
    if (body == nullptr) return;
    MaterialSidecar::CachedHash key = hash_key(c, texture, *body);
    key.hash = hash;
    sidecar(c).body_hashes[static_cast<u64>(texture.name)] = key;
}

void recipe_findings(const EditorController& c, std::vector<PreflightFinding>& out) {
    MaterialSidecar& s = sidecar(c);
    for (const Diagnostic& d : s.notes) out.push_back({Severity::Info, d.code, d.message, "Edit a map's layers again to remake its recipe."});
    if (s.recipes.empty()) return;
    const model::Document& doc = c.document();
    std::unordered_map<u32, const model::Resource*> material_of;   // texture id -> the first material binding it
    for (const model::Resource& r : doc.resources) {
        const std::vector<model::TextureBinding>* bindings = nullptr;
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) bindings = &edit->textures;
        else if (const auto* body = std::get_if<model::MaterialBody>(&r.body)) bindings = &body->bindings;
        if (bindings == nullptr) continue;
        for (const model::TextureBinding& b : *bindings) material_of.emplace(static_cast<u32>(b.texture), &r);
    }
    for (const auto& [texture_id, material] : material_of) {
        const model::Resource* texture = model::find_resource(doc, ResourceId{texture_id});
        if (texture == nullptr) continue;
        const u64 body = cached_body_hash(c, *texture);
        const auto record = std::find_if(s.recipes.rbegin(), s.recipes.rend(), [&](const RecipeRecord& r) { return r.body == body; });
        if (record == s.recipes.rend()) continue;
        for (const std::string& sha : importers::recipe_images(record->recipe)) {
            if (!recipe_source_path(c, sha).empty()) continue;
            const auto* edit = std::get_if<model::MaterialEditBody>(&material->body);
            const std::string name = edit != nullptr && edit->label && !edit->label->empty() ? *edit->label : foundation::id_name(static_cast<u64>(material->name), foundation::IdKind::Material);
            out.push_back({Severity::Warning, "MAT.RECIPE.SOURCE_MISSING", name + ": a layer's image is missing from the project's sources.",
                           "Replace the layer's image; until then the map keeps its last good look."});
            break;
        }
    }
}

}  // namespace mated
}  // namespace echo::ui
