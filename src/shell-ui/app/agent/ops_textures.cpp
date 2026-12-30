// AIP-C: the Material panel's texture slot buttons (Save as PNG, Replace, Reload, Use a texture from this map, Reset)
// and Export mesh as ec_edit ops, so the agent can extract a map, edit the file with its own tools and put it back.
// Replace and Reload encode off the UI thread (ec_job texture_prepare); the ops install the cached encode.

#include <algorithm>
#include <charconv>
#include <fstream>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

#include <echo/importers/palette_index.hpp>
#include <echo/importers/texture_tint.hpp>
#include <ui/assistant_ask.hpp>
#include <ui/material_api.hpp>
#include <ui/project_assets.hpp>

#include "content.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "texture_files.hpp"

namespace echo::agent {
namespace fs = std::filesystem;
using Controller = ui::EditorController;

namespace {

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

template <class T, class U>
Result<T> forward(const Result<U>& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

std::optional<u64> parse_hex(std::string_view text) {
    if (text.starts_with("0x")) text.remove_prefix(2);
    u64 v{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return v;
}

const char* role_name(codecs::InputRole role) {
    switch (role) {
        case codecs::InputRole::Albedo:   return "albedo";
        case codecs::InputRole::Normal:   return "normal";
        case codecs::InputRole::Surface:  return "surface";
        case codecs::InputRole::Emissive: return "emissive";
        case codecs::InputRole::Opacity:  return "opacity";
        default:                          return "other";
    }
}

const char* slot_kind_name(Controller::SlotKind kind) {
    switch (kind) {
        case Controller::SlotKind::Imported:   return "imported";
        case Controller::SlotKind::Tinted:     return "tinted";
        case Controller::SlotKind::MapTexture: return "map_texture";
        default:                               return "stock";
    }
}

std::string utf8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

// Windows paths compare without case, and through the junctions weakly_canonical resolves.
std::string folded(const fs::path& p) {
    std::error_code ec;
    fs::path canonical = fs::weakly_canonical(p, ec);
    if (ec) canonical = p.lexically_normal();
    const std::u8string generic = canonical.generic_u8string();
    std::string s(generic.begin(), generic.end());
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

bool inside(const fs::path& path, const fs::path& root) {
    if (root.empty()) return false;
    const std::string p = folded(path), r = folded(root);
    return !r.empty() && (p == r || p.starts_with(r + "/"));
}

}  // namespace

Result<fs::path> checked_local_path(const std::string& path, std::string_view what) {
    if (path.empty()) return refuse<fs::path>("E_PATH", std::string(what) + " is a full local path");
    const auto slash = [&](std::size_t i) { return i < path.size() && (path[i] == '\\' || path[i] == '/'); };
    if (slash(0) && slash(1)) return refuse<fs::path>("E_PATH", "UNC and device paths are refused; use a local folder");
    const fs::path p = fs::path(std::u8string(path.begin(), path.end()));
    if (!p.is_absolute()) return refuse<fs::path>("E_PATH", std::string(what) + " must be a full path");
    for (const fs::path& part : p) {
        if (part == "..") return refuse<fs::path>("E_PATH", "Paths with \"..\" are refused");
    }
    if (path.find(':', 2) != std::string::npos) return refuse<fs::path>("E_PATH", "A \":\" belongs only after the drive letter");
    return p;
}

Result<fs::path> checked_output_folder(const fs::path& dir);

namespace {

KeyText material_handle(u64 stock) { return KeyText("mat:", HexKey(stock), IdKind::Material); }

std::string listed_inputs(const std::vector<const codecs::ShaderInputInfo*>& inputs) {
    std::string out;
    for (const codecs::ShaderInputInfo* in : inputs) out += (out.empty() ? "" : ", ") + foundation::id_name(static_cast<u64>(in->name), IdKind::Field) + " (" + role_name(in->role) + ")";
    return out.empty() ? "it has none the editor can replace" : out;
}

// One encode per (material, input, file): the same image prepared for two slots is two entries, so applying one
// does not consume the other's.
struct PreparedKey {
    // Not the material's edit body: the first import of a batch makes one, and the batch's other encodes still fit the slot.
    u64               material_stock{}, input{};
    std::string       file;
    u32               format{};
    codecs::InputRole role{};
    u64               census_shaderset{}, census_input{};
    u32               census_element{};
    auto operator<=>(const PreparedKey&) const = default;
};

struct TintKey {
    u64                material{}, input{};
    std::array<u8, 32> base_sha{};
    int                mode{};   // -1: auto
    Rgb                linear{};
    model::HueShift    hue{};
    bool operator==(const TintKey&) const = default;
};

std::size_t body_bytes(const model::TextureBody& body) {
    std::size_t n = 0;
    for (const model::TextureMip& mip : body.mips) n += mip.blocks.size();
    return n;
}
std::size_t body_bytes(const Controller::SlotImport& s) { return body_bytes(s.texture.body); }
std::size_t body_bytes(const PreparedTint& t) { return body_bytes(t.body); }

// Encodes waiting for the op that installs them, newest last. One edit may import or tint every blue map of a level,
// so the cache is bounded by bytes (an encoded 4096-square map with its mips is about 22 MB), and an install or a
// level change empties it. Past the budget the oldest go, and their keys are remembered so the op can say so.
template <class Key, class Value>
struct PreparedCache {
    struct Entry {
        Key         key;
        Value       value;
        std::string job;
    };
    std::size_t                             budget;
    std::vector<Entry>                      entries;
    std::vector<std::pair<Key, std::string>> evicted;   // the key and the job that encoded it

    void put(Key key, Value value, std::string job) {
        erase(key);
        std::erase_if(evicted, [&](const auto& e) { return e.first == key; });
        std::size_t held = body_bytes(value);
        for (const Entry& e : entries) held += body_bytes(e.value);
        const std::size_t limit = g_test_prepared_bytes != 0 ? g_test_prepared_bytes : budget;
        while (!entries.empty() && held > limit) {
            held -= body_bytes(entries.front().value);
            if (evicted.size() >= 512) evicted.erase(evicted.begin());
            evicted.emplace_back(std::move(entries.front().key), std::move(entries.front().job));
            entries.erase(entries.begin());
        }
        entries.push_back({std::move(key), std::move(value), std::move(job)});
    }
    Entry* find(const Key& key) {
        const auto at = std::ranges::find_if(entries, [&](const Entry& e) { return e.key == key; });
        return at == entries.end() ? nullptr : &*at;
    }
    void erase(const Key& key) {
        std::erase_if(entries, [&](const Entry& e) { return e.key == key; });
    }
    std::optional<std::string> evicted_job(const Key& key) const {
        const auto at = std::ranges::find_if(evicted, [&](const auto& e) { return e.first == key; });
        return at == evicted.end() ? std::nullopt : std::optional<std::string>(at->second);
    }
    void clear() {
        entries.clear();
        evicted.clear();
    }
};
constexpr std::size_t kPreparedBytes = std::size_t{2} << 30;
std::mutex                                       g_prepared_mutex;
PreparedCache<PreparedKey, Controller::SlotImport> g_prepared{kPreparedBytes, {}, {}};
PreparedCache<TintKey, PreparedTint>             g_prepared_tints{kPreparedBytes, {}, {}};

std::string evicted_note(const std::optional<std::string>& job) {
    if (!job) return {};
    return " The prepared result of job " + *job + " was evicted: prepared encodes are held up to " + std::to_string(kPreparedBytes >> 20) +
           " MB until an op installs them, and this batch went past that. Re-run the job (or install in smaller batches):";
}

TintKey key_of(const TintPrepare& p) {
    return {p.target.ref.stock, static_cast<u64>(p.target.input), p.tint.base_sha, p.mode ? static_cast<int>(*p.mode) : -1, p.linear, p.hue};
}

const char* mode_name(model::TintMode m) {
    return m == model::TintMode::Recolour ? "recolour" : m == model::TintMode::HueShift ? "hue_shift" : "multiply";
}

f32 display_to_linear(f32 c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

// The fully saturated display colour of a hue, which a hue shift without srgb records as its picked colour.
Rgb hue_colour(f32 degrees) {
    const f32 h = degrees / 60.f, x = 1.f - std::fabs(std::fmod(h, 2.f) - 1.f);
    switch (static_cast<int>(h) % 6) {
        case 0: return {1.f, x, 0.f};
        case 1: return {x, 1.f, 0.f};
        case 2: return {0.f, 1.f, x};
        case 3: return {0.f, x, 1.f};
        case 4: return {x, 0.f, 1.f};
        default: return {1.f, 0.f, x};
    }
}

PreparedKey key_of(const TexturePrepare& p) {
    PreparedKey key{p.target.ref.stock,
                    static_cast<u64>(p.target.input),
                    folded(p.file),
                    p.format,
                    p.target.role,
                    0,
                    0,
                    0};
    if (p.census) {
        key.census_shaderset = p.census->shaderset;
        key.census_input     = p.census->input;
        key.census_element   = p.census->element;
    }
    return key;
}

Result<codecs::EditScope> scope_of(OpContext& ctx, const Json& args, std::string_view op) {
    const std::string scope = args["scope"].is_string() ? args["scope"].as_string() : std::string();
    if (scope == "everywhere") return codecs::EditScope::Everywhere;
    if (scope != "only_selected") {
        return refuse<codecs::EditScope>("E_ARGS", std::string(op) + ": scope is everywhere (every prop drawing the material) or only_selected (the props in ids)");
    }
    const auto no_ids = [&] {
        return refuse<codecs::EditScope>("E_ARGS", std::string(op) + ": only_selected needs ids, the props whose copy changes");
    };
    if (!args.find("ids") && !args.find("id")) return no_ids();
    const Result<std::vector<std::string>> handles = resolve_targets(ctx, targets_of(args));
    if (!handles.ok()) return forward<codecs::EditScope>(handles);
    const Result<std::vector<ActorId>> actors = live_actors(ctx, handles.value());
    if (!actors.ok()) return forward<codecs::EditScope>(actors);
    if (actors.value().empty()) return no_ids();
    // The slot APIs take OnlySelected from the selection, as the panel does; the batch restores the user's.
    ctx.shell.select(actors.value(), ui::SelectMode::Replace);
    return codecs::EditScope::OnlySelected;
}

// Everywhere is every prop drawing the material, so it also reaches the props an earlier only_selected edit (of this
// material, or of another one on the same props) moved onto copies of it.
Status apply_scoped(OpContext& ctx, const codecs::MaterialRef& ref, codecs::EditScope scope, const std::function<Status(codecs::EditScope)>& apply) {
    Status status = apply(scope);
    if (!status.ok() || scope != codecs::EditScope::Everywhere) return status;
    const std::vector<ActorId> copied = ctx.shell.props_drawing_copies_of(ref.stock);
    if (copied.empty()) return status;
    ctx.shell.select(copied, ui::SelectMode::Replace);
    Status on_copies = apply(codecs::EditScope::OnlySelected);
    for (const Diagnostic& d : status.diagnostics()) on_copies.add(d);
    return on_copies;
}

bool write_atomically(const fs::path& file, const std::vector<u8>& bytes) {
    fs::path temp = file;
    temp += ".part";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out.flush()) return false;
    }
    std::error_code ec;
    fs::rename(temp, file, ec);
    if (ec) fs::remove(temp, ec);
    return !ec;
}

u32 be32(const std::vector<u8>& b, std::size_t at) {
    return u32{b[at]} << 24 | u32{b[at + 1]} << 16 | u32{b[at + 2]} << 8 | u32{b[at + 3]};
}

Result<fs::path> output_file(const Json& args, std::string_view extension, const std::string& default_name) {
    if (args["path"].is_string()) return checked_output_file(args["path"].as_string(), extension, args["replace"].as_bool(false));
    std::error_code ec;
    const fs::path dir = agent_work_dir();
    fs::create_directories(dir, ec);
    return checked_output_file(utf8(dir / default_name), extension, true);
}

// texture.export's file when the agent names none: the work folder, under a name that holds the material's and the
// input's keys. The name stays a KeyText to the file (R7), so the folder gets the checks an agent-given path's does.
Result<fs::path> work_dir_file(const fs::path& dir, const KeyText& name) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!g_mutant_texture_path_unchecked) {
        if (const Result<fs::path> local = checked_local_path(utf8(dir), "path"); !local.ok()) return local;
        if (const Result<fs::path> folder = checked_output_folder(dir); !folder.ok()) return folder;
    }
    return foundation::file_in(dir, name);
}

Result<OpResult> run_export(OpContext& ctx, const Json& args) {
    const Result<SlotTarget> target = resolve_slot(ctx.shell, args["material"], args["input"]);
    if (!target.ok()) return failed_from(target);
    const Result<Controller::MaterialSlot> slot = ctx.shell.material_slot(target.value().ref, target.value().input);
    if (!slot.ok()) return failed_from(slot);
    const Result<std::vector<u8>> png = ctx.shell.material_slot_png(target.value().ref, target.value().input);
    if (!png.ok()) return failed_from(png);
    if (png.value().size() < 24) return failed("E_INTERNAL", "texture.export: the slot's PNG is truncated");
    const bool     agent_named = args["path"].is_string();
    const fs::path dir         = agent_named ? fs::path() : agent_work_dir();
    const KeyText  name        = KeyText({}, HexKey(target.value().ref.stock), IdKind::Material)
                                    .text("_")
                                    .key(HexKey(static_cast<u64>(target.value().input)), IdKind::Texture)
                                    .text(".png");
    const Result<fs::path> file = agent_named ? checked_output_file(args["path"].as_string(), ".png", args["replace"].as_bool(false)) : work_dir_file(dir, name);
    if (!file.ok()) return failed_from(file);
    if (agent_named) {
        if (const Status may = user_lets_overwrite(ctx, "texture.export", file.value()); !may.ok()) return settle(may, OpResult{});
    }
    if (!ctx.dry_run && !write_atomically(file.value(), png.value())) {
        const std::string where = agent_named ? utf8(file.value()) : "a file in " + utf8(dir);
        return failed("E_IO", "texture.export: " + where + " could not be written; check that the folder is writable");
    }
    Json value = Json::object();
    value.set("file", agent_named ? Json(utf8(file.value())) : id_json(KeyText(utf8(dir / "")).append(name)));
    value.set("width", static_cast<u64>(be32(png.value(), 16)));
    value.set("height", static_cast<u64>(be32(png.value(), 20)));
    value.set("format", "png_rgba8");
    value.set("slot", slot_kind_name(slot.value().kind));
    value.set("role", role_name(target.value().role));
    value.set("slot_dxgi_format", static_cast<u64>(slot.value().import_format));
    if (!slot.value().why.empty()) value.set("replace_refused", slot.value().why);
    OpResult result;
    result.value_json = value.dump();
    return result;
}

Result<OpResult> run_tint(OpContext& ctx, const Json& args) {
    const Result<TintPrepare> request = texture_tint_request(ctx.shell, args);
    if (!request.ok()) return failed_from(request);
    const Result<codecs::EditScope> scope = scope_of(ctx, args, "texture.tint");
    if (!scope.ok()) return failed_from(scope);
    std::optional<PreparedTint> ready = prepared_tint(request.value());
    if (!ready) {
        Json start = Json::object();
        start.set("op", "start");
        start.set("kind", "texture_prepare");
        start.set("material", id_json(material_handle(request.value().target.ref.stock)));
        for (const char* key : {"input", "mode", "srgb", "hue"}) {
            if (args.find(key)) start.set(key, args[key]);
        }
        const std::optional<std::string> evicted = prepared_tint_evicted(request.value());
        return failed_call("E_NOT_PREPARED",
                           std::string("texture.tint: ") +
                               (evicted ? "this colour's encode is gone." + evicted_note(evicted)
                                        : "this colour is not encoded for the slot yet. The encode runs off the UI thread:") +
                               " send error.call to ec_job, wait for done, then send this op again.",
                           "ec_job", std::move(start));
    }
    const TintPrepare& r = request.value();
    OpResult result;
    result.changed.push_back(material_handle(r.target.ref.stock));
    const Status status = apply_scoped(ctx, r.target.ref, scope.value(), [&](codecs::EditScope to) {
        return ctx.shell.apply_texture_tint(r.target.ref, to, r.tint, r.linear, ready->mode, model::TextureBody(ready->body), r.hue);
    });
    if (status.ok() && !ctx.dry_run) forget_prepared_tint(r);
    return settle(status, std::move(result));
}

// texture.import and texture.reload: the encode ec_job texture_prepare cached, bound as one command of the batch.
Result<OpResult> run_install(OpContext& ctx, const Json& args, std::string_view op) {
    const bool reload = op == "texture.reload";
    if (reload && args.find("file")) return failed("E_ARGS", "texture.reload reads the slot's own file; texture.import takes a `file`");
    if (!reload && !args["file"].is_string()) return failed("E_ARGS", "texture.import: file is the full path of the image to put in the slot");
    const Result<TexturePrepare> request = texture_prepare_request(ctx.shell, args);
    if (!request.ok()) return failed_from(request);
    const Result<codecs::EditScope> scope = scope_of(ctx, args, op);
    if (!scope.ok()) return failed_from(scope);
    std::optional<Controller::SlotImport> ready = prepared_texture(request.value());
    if (!ready) {
        Json start = Json::object();
        start.set("op", "start");
        start.set("kind", "texture_prepare");
        start.set("material", id_json(material_handle(request.value().target.ref.stock)));
        start.set("input", args["input"]);
        if (!reload) start.set("file", args["file"]);
        const std::optional<std::string> evicted = prepared_texture_evicted(request.value());
        return failed_call("E_NOT_PREPARED",
                           std::string(op) + ": " + utf8(request.value().file) +
                               (evicted ? " is no longer encoded." + evicted_note(evicted)
                                        : " is not encoded for this slot yet, or changed since. The encode runs off the UI thread:") +
                               " send error.call to ec_job, wait for done, then send this op again.",
                           "ec_job", std::move(start));
    }
    const SlotTarget& target = request.value().target;
    OpResult result;
    result.changed.push_back(material_handle(target.ref.stock));
    const Status status = apply_scoped(ctx, target.ref, scope.value(), [&](codecs::EditScope to) {
        return ctx.shell.replace_material_texture(target.ref, to, target.input, Controller::SlotImport(*ready));
    });
    if (status.ok() && !ctx.dry_run) forget_prepared_texture(request.value());
    return settle(status, std::move(result));
}

Result<OpResult> run_reset(OpContext& ctx, const Json& args) {
    const Result<SlotTarget> target = resolve_slot(ctx.shell, args["material"], args["input"]);
    if (!target.ok()) return failed_from(target);
    const Result<codecs::EditScope> scope = scope_of(ctx, args, "texture.reset");
    if (!scope.ok()) return failed_from(scope);
    OpResult result;
    result.changed.push_back(material_handle(target.value().ref.stock));
    return settle(apply_scoped(ctx, target.value().ref, scope.value(),
                               [&](codecs::EditScope to) { return ctx.shell.reset_material_texture(target.value().ref, to, target.value().input); }),
                  std::move(result));
}

Result<OpResult> run_use_map(OpContext& ctx, const Json& args) {
    const Result<SlotTarget> target = resolve_slot(ctx.shell, args["material"], args["input"]);
    if (!target.ok()) return failed_from(target);
    const std::optional<ui::SocketId> texture = args["texture"].is_string() ? ui::parse_socket_id(args["texture"].as_string()) : std::nullopt;
    if (!texture || texture->kind != ui::SocketKeyKind::Map) {
        const std::vector<u64> choices = ctx.shell.map_textures(target.value().role);
        std::string listed;
        for (std::size_t i = 0; i < choices.size() && i < 24; ++i) listed += (listed.empty() ? "" : ", ") + ui::map_text(ui::SocketId{ui::SocketKeyKind::Map, choices[i]});
        if (choices.size() > 24) listed += ", +" + std::to_string(choices.size() - 24);
        return failed("E_ARGS", "texture.use_map: texture is map:<hex>, a map this level's materials bind to " + std::string(role_name(target.value().role)) +
                                    " inputs: " + (listed.empty() ? "none" : listed));
    }
    const Result<codecs::EditScope> scope = scope_of(ctx, args, "texture.use_map");
    if (!scope.ok()) return failed_from(scope);
    OpResult result;
    result.changed.push_back(material_handle(target.value().ref.stock));
    return settle(apply_scoped(ctx, target.value().ref, scope.value(),
                               [&](codecs::EditScope to) { return ctx.shell.use_map_texture(target.value().ref, to, target.value().input, texture->value); }),
                  std::move(result));
}

Result<OpResult> run_mesh_export(OpContext& ctx, const Json& args) {
    const Result<std::vector<std::string>> handles = resolve_targets(ctx, targets_of(args));
    if (!handles.ok()) return failed_from(handles);
    const Result<std::vector<ActorId>> actors = live_actors(ctx, handles.value());
    if (!actors.ok()) return failed_from(actors);
    if (actors.value().empty()) return failed("E_ARGS", "mesh.export: ids names the props to export");
    Controller::MeshExportOptions options;
    options.keep_world_position = args["keep_world_position"].as_bool();
    options.every_lod           = args["every_lod"].as_bool();
    options.whole_object        = args["whole_object"].as_bool();
    if (args["part"].is_number()) {
        if (actors.value().size() != 1 || args["part"].as_number() < 0) return failed("E_ARGS", "mesh.export: part picks one model of a single object");
        options.part = static_cast<std::size_t>(args["part"].as_number());
    }
    std::string name = "mesh_" + handles.value().front();
    for (char& ch : name) {
        if (!std::isalnum(static_cast<unsigned char>(ch))) ch = '_';
    }
    const Result<fs::path> file = output_file(args, ".glb", name + ".glb");
    if (!file.ok()) return failed_from(file);
    if (args["path"].is_string()) {
        if (const Status may = user_lets_overwrite(ctx, "mesh.export", file.value()); !may.ok()) return settle(may, OpResult{});
    }
    Json value = Json::object();
    value.set("file", utf8(file.value()));
    value.set("objects", static_cast<u64>(actors.value().size()));
    OpResult result;
    if (!ctx.dry_run) {
        const ContentServices& services = content_services();
        const Status written = ctx.shell.export_mesh_file(actors.value(), options, file.value(), services.install_root ? services.install_root() : fs::path{});
        if (!written.ok()) return settle(written, std::move(result));
        std::error_code ec;
        value.set("bytes", static_cast<u64>(fs::file_size(file.value(), ec)));
        for (const Diagnostic& d : written.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
    }
    result.value_json = value.dump();
    return result;
}

const bool registered = [] {
    OpDef exported;
    exported.name      = "texture.export";
    exported.signature = "texture.export {material, input, path?, replace?}";
    exported.summary   = "Save as PNG: writes the largest mip of what a material's texture slot samples to path (a full .png path) or the "
                         "agent work folder; value: file, width, height. Edit the file with your own tools, then texture.import it.";
    exported.examples  = {R"({"op":"texture.export","material":"mat:<hex>","input":"albedo"})"};
    exported.undoable  = false;
    exported.run       = run_export;
    register_op(std::move(exported));

    OpDef imported;
    imported.name      = "texture.import";
    imported.signature = "texture.import {material, input, file, scope, ids?}";
    imported.summary   = "Replace: puts an image file in a material's texture slot (everywhere, or only_selected: the props in ids). Encode it "
                         "first with ec_job kind texture_prepare {material, input, file}; without that it refuses E_NOT_PREPARED naming the call.";
    imported.examples  = {R"({"op":"texture.import","material":"mat:<hex>","input":"albedo","file":"<full path>.png","scope":"everywhere"})"};
    imported.cost_ms   = 20;
    imported.run       = [](OpContext& ctx, const Json& args) { return run_install(ctx, args, "texture.import"); };
    register_op(std::move(imported));

    OpDef reload;
    reload.name      = "texture.reload";
    reload.signature = "texture.reload {material, input, scope, ids?}";
    reload.summary   = "Reload: reads an imported slot's file again after it changed on disk. Encode it first with ec_job kind texture_prepare "
                       "{material, input} (no file: the slot's own).";
    reload.examples  = {R"({"op":"texture.reload","material":"mat:<hex>","input":"albedo","scope":"everywhere"})"};
    reload.cost_ms   = 20;
    reload.run       = [](OpContext& ctx, const Json& args) { return run_install(ctx, args, "texture.reload"); };
    register_op(std::move(reload));

    OpDef tint;
    tint.name      = "texture.tint";
    tint.signature = "texture.tint {material, input, scope, ids?, mode, srgb?, hue?}";
    tint.summary   = "The Materials window's texture colour, always made from the slot's stock map. input may be \"auto\"; mode is recolour, multiply, auto or "
                     "hue_shift; srgb [r,g,b] 0..1 is the colour; hue is {from:[lo,hi], to, sat_scale?, feather_deg?}: "
                     "hue_shift moves only hues from lo to hi (degrees; lo above hi wraps) to `to`, keeping luminance. Encode first with "
                     "ec_job kind texture_prepare and the same material, input, mode, srgb and hue; without that it refuses E_NOT_PREPARED.";
    tint.examples  = {R"({"op":"texture.tint","material":"mat:<hex>","input":"auto","scope":"everywhere","mode":"hue_shift","hue":{"from":[200,250],"to":30}})"};
    tint.cost_ms   = 20;
    tint.run       = run_tint;
    register_op(std::move(tint));

    OpDef reset;
    reset.name      = "texture.reset";
    reset.signature = "texture.reset {material, input, scope, ids?}";
    reset.summary   = "Reset: the slot samples the material's own map again; its imported or tinted map is removed with it.";
    reset.examples  = {R"({"op":"texture.reset","material":"mat:<hex>","input":"albedo","scope":"everywhere"})"};
    reset.run       = run_reset;
    register_op(std::move(reset));

    OpDef use_map;
    use_map.name      = "texture.use_map";
    use_map.signature = "texture.use_map {material, input, texture, scope, ids?}";
    use_map.summary   = "Use a texture from this map: binds a game map (texture:\"map:<hex>\") another material of this level uses for the "
                        "same kind of input; a bad or missing texture refuses E_ARGS listing the choices.";
    use_map.examples  = {R"({"op":"texture.use_map","material":"mat:<hex>","input":"albedo","texture":"map:<hex>","scope":"everywhere"})"};
    use_map.run       = run_use_map;
    register_op(std::move(use_map));

    OpDef mesh;
    mesh.name      = "mesh.export";
    mesh.signature = "mesh.export {ids, path?, replace?, keep_world_position?, every_lod?, whole_object?, part?}";
    mesh.summary   = "Export mesh: the props' models as one binary glTF (.glb) with their maps, to path or the agent work folder; never into "
                     "the game install. Import a model with ec_job kind import_model.";
    mesh.examples  = {R"({"op":"mesh.export","ids":["<handle>"],"whole_object":true})"};
    mesh.undoable  = false;
    mesh.cost_ms   = 50;
    mesh.run       = run_mesh_export;
    register_op(std::move(mesh));
    return true;
}();

}  // namespace

Result<SlotTarget> resolve_slot(const Controller& c, const Json& material, const Json& input) {
    const std::string text = material.is_string() ? material.as_string() : std::string();
    const std::optional<u64> key = text.starts_with("mat:") ? parse_hex(std::string_view(text).substr(4)) : std::nullopt;
    if (!key) return refuse<SlotTarget>("E_ARGS", "material is a level material's id, mat:<hex>; {\"k\":\"catalog\",\"domain\":\"materials\"} lists them");
    std::vector<ActorId> statics;
    for (const model::Actor& a : c.document().actors) {
        if (!importers::drawn_models(a).empty()) statics.push_back(a.id);
    }
    const auto copy_base = [&](u64 material) -> u64 {
        for (const model::Resource& r : c.document().resources) {
            if (r.kind != model::ResourceKind::MaterialEdit || static_cast<u64>(r.name) != material) continue;
            if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) return static_cast<u64>(edit->base);
        }
        return material;
    };
    const std::vector<Controller::PanelMaterial> drawn = c.panel_materials(statics);
    auto pm = std::ranges::find_if(drawn, [&](const Controller::PanelMaterial& p) { return p.ref.stock == *key; });
    // An only_selected edit may have moved every prop drawing it onto copies; they still answer to its id.
    const bool copies_only = pm == drawn.end();
    if (copies_only) pm = std::ranges::find_if(drawn, [&](const Controller::PanelMaterial& p) { return copy_base(p.ref.stock) == *key; });
    if (pm != drawn.end()) {
        std::vector<const codecs::ShaderInputInfo*> inputs;
        for (const codecs::ShaderInputInfo& in : pm->inputs) {
            if (in.overridable) inputs.push_back(&in);
        }
        const std::string name = input.is_string() ? input.as_string() : std::string();
        const std::optional<u64> symbol = parse_hex(name);
        const codecs::ShaderInputInfo* chosen = nullptr;
        std::size_t by_role = 0;
        for (const codecs::ShaderInputInfo* in : inputs) {
            if (symbol && *symbol == static_cast<u64>(in->name)) chosen = in;
        }
        if (!chosen) {
            for (const codecs::ShaderInputInfo* in : inputs) {
                if (name == role_name(in->role)) chosen = in, ++by_role;
            }
        }
        if (!chosen || by_role > 1) {
            return refuse<SlotTarget>("E_ARGS", "input is one of " + text + "'s texture slots, by symbol or by a role it has one of: " + listed_inputs(inputs));
        }
        return SlotTarget{copies_only ? codecs::MaterialRef{*key, std::nullopt} : pm->ref, chosen->name, chosen->role};
    }
    return refuse<SlotTarget>("MAT.REF.UNKNOWN", text + " is not drawn by this level's static props");
}

fs::path agent_work_dir() {
    const ContentServices& services = content_services();
    if (services.work_dir) {
        if (fs::path dir = services.work_dir(); !dir.empty()) return dir;
    }
    std::error_code ec;
    return fs::temp_directory_path(ec) / "echo_editor_agent";
}

Result<fs::path> checked_write_path(const std::string& path, std::string_view what) {
    const Result<fs::path> p = checked_local_path(path, what);
    if (!p.ok()) return p;
    if (folded(p.value()).starts_with("//")) return refuse<fs::path>("E_PATH", std::string(what) + " leads to a network folder; use a local one");
    const ContentServices& services = content_services();
    if (inside(p.value(), services.install_root ? services.install_root() : fs::path{})) {
        return refuse<fs::path>("E_PATH", "Exports never go into the game folder; use the agent work folder or another folder");
    }
    if (inside(p.value(), services.corpus_root ? services.corpus_root() : fs::path{})) {
        return refuse<fs::path>("E_PATH", "Exports never go into the game files the editor reads (the corpus); use another folder");
    }
    return p;
}

Result<fs::path> checked_output_file(const std::string& path, std::string_view extension, bool replace) {
    const Result<fs::path> p = checked_local_path(path, "path");
    if (!p.ok()) return p;
    if (g_mutant_texture_path_unchecked) return p;
    std::string ext = utf8(p.value().extension());
    for (char& ch : ext) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (ext != extension) return refuse<fs::path>("E_PATH", "path must end in " + std::string(extension));
    if (const Result<fs::path> folder = checked_output_folder(p.value().parent_path()); !folder.ok()) return folder;
    std::error_code ec;
    const fs::file_type there = fs::symlink_status(p.value(), ec).type();
    if (there == fs::file_type::not_found) return p;
    if (there != fs::file_type::regular) return refuse<fs::path>("E_PATH", "path names a folder or a link, not a plain file");
    if (!replace) return refuse<fs::path>("E_EXISTS", "A file is there already: " + path + ". Choose another name, or pass replace:true if the user wants it replaced; the editor then asks him");
    return p;
}

Status user_says_yes(const std::string& what, const std::string& question, std::span<const fs::path> files, bool danger) {
    ui::AssistantAsks& asks = ui::assistant_asks();
    const auto refuse_with = [](std::string code, std::string message) { return Status(std::vector{agent_error(std::move(code), std::move(message))}); };
    std::error_code                 ec;
    std::vector<fs::file_time_type> now;
    for (const fs::path& file : files) now.push_back(fs::last_write_time(file, ec));
    if (const std::optional<ui::OneYes> yes = std::exchange(asks.yes, std::nullopt);
        yes && yes->question == question && yes->files_were == now && std::chrono::steady_clock::now() < yes->until) {
        return {};
    }
    const bool posted = ui::post_assistant_ask({what, question, danger, nullptr, [question, now = std::move(now)](shell::Shell&) {
        ui::assistant_asks().yes = ui::OneYes{question, now, std::chrono::steady_clock::now() + std::chrono::minutes(10)};
        return Status();
    }});
    if (!posted) return refuse_with("E_BUSY", "a question is still waiting for the user's answer");
    return refuse_with("E_NEEDS_USER", what + R"(: nothing was done. The editor asks the user first; when {"k":"asked"} says done, send this again)");
}

Status user_lets_replace(const OpContext& ctx, const std::string& op, const fs::path& file, const std::string& question) {
    if (ctx.dry_run || ui::assistant_asks().may_replace) return {};
    return user_says_yes(op, question, std::span(&file, 1), true);
}

Status user_lets_overwrite(const OpContext& ctx, const std::string& op, const fs::path& file) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(file, ec))) return {};
    return user_lets_replace(ctx, op, file, "Replace this file?\n" + utf8(file) + "\nWhat is in it now is lost.");
}

// A file directly in `dir` is inside a root exactly when `dir` is, so the folder decides.
Result<fs::path> checked_output_folder(const fs::path& dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return refuse<fs::path>("E_PATH", "path's folder does not exist");
    if (const Result<fs::path> open = checked_write_path(utf8(dir), "path"); !open.ok()) return open;
    const ContentServices& services = content_services();
    const fs::path exports = services.project_folder ? services.project_folder() : fs::path{};
    if (!exports.empty() && inside(dir, exports.parent_path())) {
        return refuse<fs::path>("E_PATH", "Exports never go into the project's own folder; use the agent work folder or another folder");
    }
    return dir;
}

Result<TexturePrepare> texture_prepare_request(const Controller& c, const Json& args) {
    const Result<SlotTarget> target = resolve_slot(c, args["material"], args["input"]);
    if (!target.ok()) return forward<TexturePrepare>(target);
    const Result<Controller::MaterialSlot> slot = c.material_slot(target.value().ref, target.value().input);
    if (!slot.ok()) return forward<TexturePrepare>(slot);
    if (!slot.value().why.empty()) return refuse<TexturePrepare>("MAT.SLOT.FIXED", slot.value().why);
    TexturePrepare request{target.value(), {}, slot.value().import_format, slot.value().census};
    if (args["file"].is_string()) {
        const Result<fs::path> file = checked_local_path(args["file"].as_string(), "file");
        if (!file.ok()) return forward<TexturePrepare>(file);
        std::error_code ec;
        if (!fs::is_regular_file(file.value(), ec)) return refuse<TexturePrepare>("E_PATH", "No file is at " + args["file"].as_string());
        request.file = file.value();
    } else if (slot.value().kind == Controller::SlotKind::Imported && slot.value().source) {
        request.file = slot.value().source->file;
        if (request.file.empty())
            return refuse<TexturePrepare>("TEX.SLOT.NOT_CHOSEN", "the user has not chosen " + path_utf8(slot.value().source->not_chosen) + " on this PC, so it is not read; name the image in file");
    } else {
        return refuse<TexturePrepare>("TEX.SLOT.NO_SOURCE", "file is the full path of the image to import; without one the slot must hold an imported file to reload");
    }
    return request;
}

Result<Json> run_texture_prepare(const TexturePrepare& request) {
    if (g_test_prepare_hold) g_test_prepare_hold();
    Result<Controller::SlotImport> imported = Controller::import_slot_file(request.file, request.format, request.target.role, request.census);
    if (!imported.ok()) return forward<Json>(imported);
    const model::TextureBody& body = imported.value().texture.body;
    Json out = Json::object();
    out.set("file", utf8(request.file));
    set_id(out, "material", HexKey(request.target.ref.stock), IdKind::Material, "mat:");
    set_id(out, "input", HexKey(static_cast<u64>(request.target.input)), IdKind::Field);
    if (!body.mips.empty()) {
        out.set("width", static_cast<u64>(body.mips.back().width));
        out.set("height", static_cast<u64>(body.mips.back().height));
    }
    out.set("source_width", static_cast<u64>(imported.value().texture.source_width));
    out.set("source_height", static_cast<u64>(imported.value().texture.source_height));
    out.set("dxgi_format", static_cast<u64>(body.dxgi_format));
    Json notes = Json::array();
    for (const Diagnostic& d : imported.value().texture.notes) notes.push(d.message);
    out.set("notes", std::move(notes));
    std::lock_guard lock(g_prepared_mutex);
    g_prepared.put(key_of(request), std::move(imported.value()), request.job);
    return out;
}

std::optional<Controller::SlotImport> prepared_texture(const TexturePrepare& request) {
    const PreparedKey key = key_of(request);
    const std::optional<ui::SourceStamp> now = ui::stamp_source(request.file);
    std::lock_guard lock(g_prepared_mutex);
    const auto* at = g_prepared.find(key);
    if (at == nullptr) return std::nullopt;
    if (!now || (*now != at->value.stamp && !g_mutant_texture_prepare_ignores_stamp)) {
        g_prepared.erase(key);
        return std::nullopt;
    }
    return at->value;
}

std::optional<std::string> prepared_texture_evicted(const TexturePrepare& request) {
    std::lock_guard lock(g_prepared_mutex);
    return g_prepared.evicted_job(key_of(request));
}

void forget_prepared_texture(const TexturePrepare& request) {
    std::lock_guard lock(g_prepared_mutex);
    g_prepared.erase(key_of(request));
}

void clear_prepared_textures() {
    std::lock_guard lock(g_prepared_mutex);
    g_prepared.clear();
    g_prepared_tints.clear();
}

bool is_tint_request(const Json& args) { return args.find("mode") != nullptr; }

Result<TintPrepare> texture_tint_request(const Controller& c, const Json& args) {
    Result<SlotTarget> target = resolve_slot(c, args["material"], args["input"]);
    if (!target.ok() && args["input"].is_string() && args["input"].as_string() == "auto") {
        target = resolve_slot(c, args["material"], Json("albedo"));
        if (!target.ok()) target = resolve_slot(c, args["material"], Json("emissive"));
    }
    if (!target.ok()) return forward<TintPrepare>(target);
    TintPrepare request{target.value(), {}, std::nullopt, {1.f, 1.f, 1.f}, {}};
    const std::string mode = args["mode"].is_string() ? args["mode"].as_string() : std::string();
    if (mode == "recolour") request.mode = model::TintMode::Recolour;
    else if (mode == "multiply") request.mode = model::TintMode::Multiply;
    else if (mode == "hue_shift") request.mode = model::TintMode::HueShift;
    else if (mode != "auto") return refuse<TintPrepare>("E_ARGS", "mode is recolour (keeps the shading), multiply, auto (the panel's pick for this map) or hue_shift");
    const bool hue_shift = request.mode == model::TintMode::HueShift;

    const Json& hue = args["hue"];
    if (!hue_shift && args.find("hue")) return refuse<TintPrepare>("E_ARGS", "hue is read only with mode hue_shift");
    if (hue_shift) {
        const Json& from = hue["from"];
        const auto degrees = [](const Json& v) { return v.is_number() && v.as_number() >= 0 && v.as_number() < 360; };
        if (!from.is_array() || from.size() != 2 || !degrees(from[std::size_t{0}]) || !degrees(from[std::size_t{1}]) || !degrees(hue["to"])) {
            return refuse<TintPrepare>("E_ARGS", "hue_shift needs hue {from:[lo,hi], to}: degrees from 0 to below 360; lo above hi wraps through red");
        }
        request.hue.from_lo   = static_cast<f32>(from[std::size_t{0}].as_number());
        request.hue.from_hi   = static_cast<f32>(from[std::size_t{1}].as_number());
        request.hue.to        = static_cast<f32>(hue["to"].as_number());
        request.hue.sat_scale = static_cast<f32>(hue["sat_scale"].as_number(1.0));
        request.hue.feather   = static_cast<f32>(hue["feather_deg"].as_number(0.0));
        if (!(request.hue.sat_scale >= 0.f && request.hue.sat_scale <= 4.f && request.hue.feather >= 0.f && request.hue.feather <= 180.f)) {
            return refuse<TintPrepare>("E_ARGS", "hue.sat_scale is 0 to 4 and hue.feather_deg 0 to 180");
        }
    }

    const Json& srgb = args["srgb"];
    Rgb display = hue_colour(request.hue.to);
    if (args.find("srgb")) {
        const auto unit = [](const Json& v) { return v.is_number() && v.as_number() >= 0 && v.as_number() <= 1; };
        if (!srgb.is_array() || srgb.size() != 3 || !unit(srgb[std::size_t{0}]) || !unit(srgb[std::size_t{1}]) || !unit(srgb[std::size_t{2}])) {
            return refuse<TintPrepare>("E_ARGS", "srgb is [r,g,b], display values from 0 to 1");
        }
        display = {static_cast<f32>(srgb[std::size_t{0}].as_number()), static_cast<f32>(srgb[std::size_t{1}].as_number()),
                   static_cast<f32>(srgb[std::size_t{2}].as_number())};
    } else if (!hue_shift) {
        return refuse<TintPrepare>("E_ARGS", "srgb [r,g,b] (display values 0 to 1) is the colour to tint with");
    }
    request.linear = {display_to_linear(display.r), display_to_linear(display.g), display_to_linear(display.b)};

    Result<Controller::TintTarget> tint = c.texture_tint_target(request.target.ref, request.target.input);
    if (!tint.has_value()) return forward<TintPrepare>(tint);
    request.tint = tint.value();
    return request;
}

Result<Json> run_texture_tint(const TintPrepare& request, const importers::DecodedChain& base) {
    if (g_test_prepare_hold) g_test_prepare_hold();
    PreparedTint ready{request.mode.value_or(importers::default_tint_mode(base)), {}};
    if (!(ready.mode == model::TintMode::Multiply && request.linear == Rgb{1.f, 1.f, 1.f})) {
        Result<model::TextureBody> body = importers::tint_texture(base, base.dxgi_format, request.linear, ready.mode, request.hue);
        if (!body.has_value()) return forward<Json>(body);
        ready.body = std::move(body.value());
    }
    Json out = Json::object();
    set_id(out, "material", HexKey(request.target.ref.stock), IdKind::Material, "mat:");
    set_id(out, "input", HexKey(static_cast<u64>(request.target.input)), IdKind::Field);
    out.set("mode", mode_name(ready.mode));
    if (!ready.body.mips.empty()) {
        out.set("width", static_cast<u64>(ready.body.mips.back().width));
        out.set("height", static_cast<u64>(ready.body.mips.back().height));
    }
    out.set("dxgi_format", static_cast<u64>(ready.body.dxgi_format));
    std::lock_guard lock(g_prepared_mutex);
    g_prepared_tints.put(key_of(request), std::move(ready), request.job);
    return out;
}

std::optional<PreparedTint> prepared_tint(const TintPrepare& request) {
    std::lock_guard lock(g_prepared_mutex);
    const auto* at = g_prepared_tints.find(key_of(request));
    return at ? std::optional<PreparedTint>(at->value) : std::nullopt;
}

std::optional<std::string> prepared_tint_evicted(const TintPrepare& request) {
    std::lock_guard lock(g_prepared_mutex);
    return g_prepared_tints.evicted_job(key_of(request));
}

void forget_prepared_tint(const TintPrepare& request) {
    std::lock_guard lock(g_prepared_mutex);
    g_prepared_tints.erase(key_of(request));
}

}  // namespace echo::agent
