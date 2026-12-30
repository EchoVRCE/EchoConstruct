#include <ui/material_recipe.hpp>
#include <ui/mesh_source.hpp>
#include <ui/project_assets.hpp>

#include "material_file_internal.hpp"
#include "material_sidecar.hpp"

#include <echo/document-model/command_stack.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/persistence/blob_ref.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

constexpr u32 kSrgbRgba8 = 29;   // DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: a lossless decode, read back in linear light
// A Document map a recipe layer names is kept as its own body, so it decodes exactly as the map it copied.
constexpr std::string_view kBodyExtension = ".ectex";
constexpr std::array<std::string_view, 12> kImageExtensions{".png", ".jpg", ".jpeg", ".bmp", ".tif", ".tiff", ".gif", ".tga", ".hdr", ".dds", ".webp", kBodyExtension};

Status refused(std::string code, std::string message) {
    Status s;
    s.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return s;
}

template <class T>
Result<T> refused_result(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}


std::string lower_extension(const fs::path& file) {
    std::string ext = echo::path_utf8(file.extension());
    for (char& ch : ext) ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
    return ext;
}

fs::path find_source(std::span<const fs::path> stores, std::string_view sha) {
    if (!is_plain_file_name(sha)) return {};   // the map's own files name it
    std::error_code ec;
    for (const fs::path& store : stores) {
        if (store.empty()) continue;
        for (const std::string_view ext : kImageExtensions) {
            fs::path p = store / std::string(sha);
            p += std::string(ext);
            if (fs::is_regular_file(p, ec)) return p;
        }
    }
    return {};
}

// The project's store, any store a Save As is still carrying into it, then the untitled store.
std::vector<fs::path> stores_of(const EditorController& c) {
    const fs::path&       project = c.session().project_path();
    std::vector<fs::path> stores{mated::source_store(project)};
    if (!project.empty()) {
        for (fs::path& arriving : mated::arriving_sources(project)) stores.push_back(std::move(arriving));
        stores.push_back(mated::source_store({}));
    }
    return stores;
}

bool to_recipe_image(Result<importers::DecodedMip> mip, importers::RecipeImage& out) {
    if (!mip.has_value() || mip.value().width == 0 || mip.value().height == 0) return false;
    out.width = mip.value().width;
    out.height = mip.value().height;
    out.rgba = std::move(mip.value().rgba);
    return true;
}

u32 max_side_for(u32 width, u32 height) { return width == 0 && height == 0 ? importers::kRecipeMaxSide : std::max(width, height); }

importers::RecipeTarget target_of(codecs::InputRole role) {
    switch (role) {
        case codecs::InputRole::Albedo: return importers::RecipeTarget::Colour;
        case codecs::InputRole::Emissive: return importers::RecipeTarget::Glow;
        case codecs::InputRole::Normal: return importers::RecipeTarget::Normal;
        case codecs::InputRole::Surface: return importers::RecipeTarget::Surface;
        case codecs::InputRole::Opacity: return importers::RecipeTarget::Opacity;
        case codecs::InputRole::Unknown: break;
    }
    return importers::RecipeTarget::Mask;
}

std::size_t bindings_of(const model::Document& doc, ResourceId texture) {
    std::size_t n = 0;
    const auto count = [&](const std::vector<model::TextureBinding>& bindings) {
        for (const model::TextureBinding& b : bindings) n += b.texture == texture ? 1 : 0;
    };
    for (const model::Resource& r : doc.resources) {
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) count(edit->textures);
        else if (const auto* body = std::get_if<model::MaterialBody>(&r.body)) count(body->bindings);
    }
    return n;
}

std::string one_line(std::string json) {
    for (char& ch : json)
        if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';   // whitespace outside strings; inside, JSON escapes them
    return json;
}

std::optional<std::vector<u8>> read_bytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

Result<std::string> store_source(EditorController& c, const std::vector<u8>& bytes, const std::string& ext) {
    Result<model::Sha256> sha = persist::sha256(bytes);
    if (!sha.has_value()) return Result<std::string>(std::vector<Diagnostic>(sha.diagnostics().begin(), sha.diagnostics().end()));
    const std::string hex = persist::sha256_hex(sha.value());
    const fs::path store = mated::source_store(c.session().project_path());
    const fs::path stored = store / (hex + ext);
    std::error_code ec;
    if (fs::is_regular_file(stored, ec)) return hex;
    fs::create_directories(store, ec);
    fs::path temp = stored;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out.flush()) {
            out.close();
            fs::remove(temp, ec);
            return refused_result<std::string>("TEX.IMPORT.WRITE", "The image could not be copied into " + echo::path_utf8(store) + ".");
        }
    }
    fs::rename(temp, stored, ec);
    if (ec && !fs::is_regular_file(stored)) {
        fs::remove(temp, ec);
        return refused_result<std::string>("TEX.IMPORT.WRITE", "The image could not be copied into " + echo::path_utf8(store) + ".");
    }
    return hex;
}

const model::TextureBody* document_texture(const model::Document& doc, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == name) return std::get_if<model::TextureBody>(&r.body);
    return nullptr;
}

// A StockMap source naming a Document texture (the slot's current made or imported map) would dangle once this
// install, or a later one, removes that texture. The recorded recipe keeps a copy of its body as an Image source.
Result<importers::TextureRecipe> own_document_maps(EditorController& c, importers::TextureRecipe recipe) {
    if (mated::g_mutant_recipe_names_document_map) return recipe;
    std::vector<std::pair<u64, std::string>> stored;
    std::vector<Diagnostic> failed;
    const auto own = [&](importers::RecipeSource& s) {
        if (s.kind != importers::SourceKind::StockMap || !failed.empty()) return;
        auto it = std::ranges::find(stored, s.stock_texture, &std::pair<u64, std::string>::first);
        if (it == stored.end()) {
            const model::TextureBody* body = document_texture(c.document(), s.stock_texture);
            if (body == nullptr) return;   // a corpus map, which the corpus keeps
            Result<std::string> sha = store_source(c, ecmat_detail::ectex_bytes(*body), std::string(kBodyExtension));
            if (!sha.has_value()) {
                failed.assign(sha.diagnostics().begin(), sha.diagnostics().end());
                return;
            }
            stored.emplace_back(s.stock_texture, sha.value());
            it = stored.end() - 1;
        }
        s.kind = importers::SourceKind::Image;
        s.image = it->second;
        s.stock_texture = 0;
    };
    for (importers::RecipeLayer& layer : recipe.layers) {
        own(layer.colour);
        if (layer.mask) own(*layer.mask);
    }
    if (recipe.normal_base) own(*recipe.normal_base);
    for (std::optional<importers::RecipeSource>& channel : recipe.surface.channel)
        if (channel) own(*channel);
    if (!failed.empty()) return Result<importers::TextureRecipe>(std::move(failed));
    return recipe;
}

}  // namespace

Result<std::string> add_recipe_source(EditorController& c, const fs::path& image) {
    const std::optional<std::vector<u8>> bytes = read_bytes(image);
    if (!bytes) return refused_result<std::string>("TEX.IMPORT.READ", "The file " + echo::path_utf8(image) + " can't be read.");
    const std::string ext = lower_extension(image);
    if (bytes->empty() || std::ranges::find(kImageExtensions, std::string_view(ext)) == kImageExtensions.end()) {
        return refused_result<std::string>("TEX.IMPORT.READ", "The file " + echo::path_utf8(image) + " is not an image a layer can use.");
    }
    return store_source(c, *bytes, ext);
}

fs::path recipe_source_path(const EditorController& c, std::string_view sha) { return find_source(stores_of(c), sha); }

importers::RecipeInputs recipe_inputs(const EditorController& c) {
    struct Corpus {
        std::mutex            mutex;
        CorpusTextureProvider textures;
        explicit Corpus(fs::path root) : textures(std::move(root)) {}
    };
    const auto corpus = std::make_shared<Corpus>(c.session().corpus());
    importers::RecipeInputs inputs;
    inputs.image = [stores = stores_of(c)](std::string_view sha, u32 width, u32 height, importers::RecipeImage& out) {
        const fs::path file = find_source(stores, sha);
        if (file.empty()) return false;
        if (lower_extension(file) == kBodyExtension) {
            const std::optional<std::vector<u8>> bytes = read_bytes(file);
            Result<model::TextureBody> body = bytes ? ecmat_detail::ectex_body(*bytes, echo::path_utf8(file)) : Result<model::TextureBody>();
            return body.has_value() && to_recipe_image(importers::decode_body_mip(body.value(), max_side_for(width, height)), out);
        }
        importers::TextureImportRequest request;
        request.dxgi_format = kSrgbRgba8;
        request.role = codecs::InputRole::Albedo;
        Result<importers::TextureImportResult> decoded = importers::import_texture_file(file, request);
        return decoded.has_value() && to_recipe_image(importers::decode_body_mip(decoded.value().body, max_side_for(width, height)), out);
    };
    inputs.stock = [corpus](u64 stock_texture, u32 width, u32 height, importers::RecipeImage& out) {
        const std::lock_guard lock(corpus->mutex);
        render::TextureBlobs  blobs;
        if (!corpus->textures.fetch(Symbol64{stock_texture}, blobs)) return false;
        const importers::PackfileFetch fetch = [&](u64 packfile, u32, std::vector<u8>& bytes) {
            return corpus->textures.fetch_packfile(Symbol64{packfile}, bytes);
        };
        return to_recipe_image(importers::decode_mip(blobs.resource, blobs.sidecar, fetch, max_side_for(width, height)), out);
    };
    return inputs;
}

importers::RecipeInputs mated::with_document_maps(const EditorController& c, const importers::TextureRecipe& recipe,
                                                  importers::RecipeInputs inputs) {
    auto bodies = std::make_shared<std::unordered_map<u64, model::TextureBody>>();
    for (const u64 id : importers::recipe_stock_textures(recipe))
        for (const model::Resource& r : c.document().resources)
            if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == id)
                if (const auto* body = std::get_if<model::TextureBody>(&r.body)) bodies->emplace(id, *body);
    if (bodies->empty()) return inputs;
    inputs.stock = [bodies, corpus = std::move(inputs.stock)](u64 id, u32 width, u32 height, importers::RecipeImage& out) {
        const auto it = bodies->find(id);
        if (it == bodies->end()) return corpus && corpus(id, width, height, out);
        return to_recipe_image(importers::decode_body_mip(it->second, max_side_for(width, height)), out);
    };
    return inputs;
}

std::optional<importers::TextureRecipe> slot_recipe(const EditorController& c, const codecs::MaterialRef& ref, Symbol64 input) {
    const mated::MaterialSidecar& s = mated::sidecar(c);
    if (g_mutant_recipe_by_material) {
        if (s.recipes.empty()) return std::nullopt;
        return s.recipes.back().recipe;
    }
    const model::Resource* texture = mated::slot_texture(c, ref, input);
    if (texture == nullptr || s.recipes.empty()) return std::nullopt;
    const u64 body = mated::cached_body_hash(c, *texture);
    for (auto r = s.recipes.rbegin(); r != s.recipes.rend(); ++r)
        if (r->body == body) return r->recipe;
    return std::nullopt;
}

Result<RecipeSlotFormat> recipe_slot_format(const EditorController& c, const codecs::MaterialRef& ref, Symbol64 input) {
    Result<EditorController::MaterialSlot> slot = c.material_slot(ref, input);
    if (!slot.has_value()) return Result<RecipeSlotFormat>(std::vector<Diagnostic>(slot.diagnostics().begin(), slot.diagnostics().end()));
    const EditorController::MaterialSlot& now = slot.value();
    if (!now.why.empty()) return refused_result<RecipeSlotFormat>("MAT.SLOT.FIXED", now.why);
    RecipeSlotFormat f;
    f.dxgi_format = now.import_format;
    f.census = now.census;
    f.role = now.role;
    f.target = target_of(now.role);
    f.bound_texture = now.texture;
    if (const model::Resource* texture = mated::slot_texture(c, ref, input)) {
        f.bound_texture = static_cast<u64>(texture->name);
        const auto* body = std::get_if<model::TextureBody>(&texture->body);
        if (body != nullptr && !body->mips.empty()) f.default_side = std::max(body->mips.back().width, body->mips.back().height);
        f.owned = bindings_of(c.document(), texture->id) == 1;
    }
    return f;
}

Status install_recipe_texture(EditorController& c, const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 input,
                              const importers::TextureRecipe& recipe_in, importers::TextureImportResult encoded, CommandId join) {
    if (join != CommandId{} && !c.session().commands().joins_open_group(join)) {
        return refused("MAT.RECIPE.STALE", "The edit this map was made for was undone or replaced; nothing changed.");
    }
    Result<importers::TextureRecipe> owned = own_document_maps(c, recipe_in);
    if (!owned.has_value()) return Status(std::vector<Diagnostic>(owned.diagnostics().begin(), owned.diagnostics().end()));
    const importers::TextureRecipe& recipe = owned.value();
    Result<u64> recipe_hash = importers::recipe_hash(recipe);
    if (!recipe_hash.has_value()) return Status(std::vector<Diagnostic>(recipe_hash.diagnostics().begin(), recipe_hash.diagnostics().end()));
    Result<std::string> json = importers::recipe_to_json(recipe);
    if (!json.has_value()) return Status(std::vector<Diagnostic>(json.diagnostics().begin(), json.diagnostics().end()));
    const u64 body_hash = texture_body_hash(encoded.body);

    const model::Resource* material = ref.document ? model::find_resource(c.document(), *ref.document) : nullptr;
    Status written;
    if (material != nullptr && std::holds_alternative<model::MaterialBody>(material->body)) {
        const std::string map = c.session().export_map_name();
        std::optional<u64> name;
        for (u32 n = 0; !name; ++n) {
            Result<keys::MapScopedKey> key = keys::map_scoped(map, "tex/recipe_", foundation::HexKey(recipe_hash.value()), "/" + std::to_string(n));
            if (!key.has_value()) return refused("TEX.SLOT.NAME", "This map has no name to file the made texture under. Name the map first.");
            const u64 candidate = static_cast<u64>(key.value().hash);
            const bool taken = std::ranges::any_of(c.document().resources, [&](const model::Resource& r) {
                return r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == candidate;
            });
            if (!taken) name = candidate;
        }
        written = mated::bind_body_texture(c, material->id, input, *name, std::move(encoded.body), join);
    } else {
        // A stamp-less import is a made map: replace_material_texture records no source file for it, so it offers no Reload.
        EditorController::SlotImport made{fs::path{} / foundation::HexKey(recipe_hash.value(), foundation::kRecipePng), SourceStamp{}, std::move(encoded)};
        written = mated::with_material_key(c, join, [&] { return c.replace_material_texture(ref, scope, input, std::move(made)); });
    }
    if (!written.ok()) return written;

    mated::MaterialSidecar& s = mated::sidecar(c);
    const model::Resource* bound = mated::slot_texture(c, ref, input);
    s.recipes.push_back({bound ? static_cast<u64>(bound->name) : 0, body_hash, recipe, one_line(std::move(json.value()))});
    if (bound != nullptr) mated::remember_body_hash(c, *bound, body_hash);
    return written;
}

}  // namespace echo::ui
