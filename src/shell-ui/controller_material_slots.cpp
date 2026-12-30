// Texture slots (MATERIALS_SPLITTER §6.8, packet P8): Replace with an imported file, Use a texture from this map,
// Save as PNG, Reload when the file changed, Reset. Each change is one undo entry on the material's edit, which the
// preview, the bake and the export all lower the same way (lower_material_edit).
#include <algorithm>
#include <cstdio>
#include <set>

#include <echo/foundation/primitives.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/platform_types.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/texture_cache.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/renderer/material_scene.hpp>
#include <ui/controller.hpp>
#include <ui/duplicate_asset.hpp>
#include <ui/finding_text.hpp>
#include <ui/material_api.hpp>
#include <ui/material_recipe.hpp>

#include "material_sidecar.hpp"

namespace echo::ui {
namespace fs = std::filesystem;

namespace detail {
bool g_map_texture_mutant_unmarked = false;   // tests only: Use map texture's streamed copy is added without its mark
bool g_slots_mutant_refuse_converted = false;   // must-fail (--mattex6-mutant slots-refuse): Replace texture refuses a converted material
// controller_materials.cpp: `edit` on the game material's current version when each setting it changes is still
// there (MAT.STALE_BASE otherwise), and the notice that says it was carried over.
Result<model::MaterialEditBody> carried_edit(const EditorController&, const model::MaterialEditBody& edit, u64 stock,
                                             const std::vector<u8>& now_bytes, const model::Sha256& now_sha);
Diagnostic carried_notice(const EditorController&, u64 stock);
}

namespace {

const std::string kChangeTexture = "Change texture";
const std::string kResetTexture = "Reset texture";

Status blocked(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

template <class T>
Result<T> refused(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

template <class T, class From>
Result<T> carried(const From& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

template <class From>
Status failed(const From& result) {
    return Status(std::vector<Diagnostic>(result.diagnostics().begin(), result.diagnostics().end()));
}

const model::Resource* named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

const model::MaterialEditBody* edit_of(const model::Document& doc, u64 stock, ResourceId* id = nullptr) {
    const model::Resource* r = named(doc, model::ResourceKind::MaterialEdit, stock);
    const auto* body = r != nullptr ? std::get_if<model::MaterialEditBody>(&r->body) : nullptr;
    if (body != nullptr && id != nullptr) *id = r->id;
    return body;
}

std::optional<codecs::MaterialResource> decode_material(const std::vector<u8>& bytes) {
    codecs::MaterialReader reader;
    std::string            error;
    if (!reader.decode(bytes, error)) return std::nullopt;
    return reader.resource();
}


// The Document texture that carries a streamed stock map for "Use map texture": one per stock map and map.
Result<keys::MapScopedKey> map_copy_key(std::string_view map, u64 stock) { return keys::map_scoped(map, "tex/map/", foundation::HexKey(stock)); }

// The game raises a stock map past its resident mips only for a model whose streaming list names it.
bool streams_mips(const render::TextureBlobs& blobs) {
    codecs::TextureReader reader;
    std::string           error;
    return reader.decode(blobs.resource, blobs.sidecar, error) && reader.resource().res_mips < reader.resource().total_mips;
}

bool binds(const model::MaterialEditBody& edit, ResourceId texture) {
    return std::any_of(edit.textures.begin(), edit.textures.end(), [&](const model::TextureBinding& b) { return b.texture == texture; });
}

bool before_signed(Symbol64 a, Symbol64 b) {
    return static_cast<i64>(static_cast<u64>(a)) < static_cast<i64>(static_cast<u64>(b));
}

bool same_file(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec) || a.lexically_normal() == b.lexically_normal();
}

Status not_chosen(const TextureSource& source) {
    return blocked("TEX.SLOT.NOT_CHOSEN", echo::path_utf8(source.not_chosen.filename()) + " was not read: you have not chosen it on this PC. Use Replace to pick the file.");
}

// The file's stem as a key segment: lower-case letters, digits and underscores.
std::string key_stem(const fs::path& file) {
    std::string stem;
    for (const char8_t c : file.stem().u8string()) {
        if (stem.size() == 48) break;
        const char ascii = static_cast<char>(c);
        if (ascii >= 'A' && ascii <= 'Z') stem += static_cast<char>(ascii - 'A' + 'a');
        else if ((ascii >= 'a' && ascii <= 'z') || (ascii >= '0' && ascii <= '9')) stem += ascii;
        else if (!stem.empty() && stem.back() != '_') stem += '_';
    }
    while (!stem.empty() && stem.back() == '_') stem.pop_back();
    return stem.empty() ? "texture" : stem;
}

// The largest mip of a stock texture as it is stored, streamed from the packfiles when it is not resident.
Result<model::TextureBody> stock_largest_mip(render::TextureProvider& textures, u64 key) {
    render::TextureBlobs blobs;
    if (!textures.fetch(Symbol64{key}, blobs)) {
        return refused<model::TextureBody>("TEX.DECODE.MISSING", "The texture is not in the game files this editor reads.");
    }
    codecs::TextureReader reader;
    std::string           error;
    if (!reader.decode(blobs.resource, blobs.sidecar, error)) {
        return refused<model::TextureBody>("TEX.DECODE.HEADER", "The texture resource does not decode: " + error);
    }
    const codecs::TextureResource& res = reader.resource();
    if (res.is_volume || res.array_size > 1 || res.total_mips == 0 || res.res_mips == 0 || res.res_mips > res.total_mips) {
        return refused<model::TextureBody>("TEX.DECODE.SHAPE", "Only a single 2-D texture can be saved as PNG.");
    }
    model::TextureMip mip{res.full_width, res.full_height, {}};
    const u64 expected = codecs::dxgi_image_bytes(res.dxgi_format, mip.width, mip.height);
    if (res.res_mips < res.total_mips) {
        u64 asset = 0;
        u32 asset_bytes = 0;
        if (!res.streamed_asset_for_level(0, asset, asset_bytes) || !textures.fetch_packfile(Symbol64{asset}, mip.blocks)) {
            return refused<model::TextureBody>("TEX.DECODE.STREAMED_MIP", "The texture's largest mip streams from a game file that could not be read. Check the game files in Settings, then try again.");
        }
    } else if (const u8* data = res.image_data(0); data != nullptr && !res.images.empty() && res.images[0].width == mip.width
                                                    && res.images[0].height == mip.height) {
        mip.blocks.assign(data, data + res.images[0].bytes);
    }
    if (expected == 0 || mip.blocks.size() != expected) {
        return refused<model::TextureBody>("TEX.DECODE.HEADER", "The texture's largest mip does not hold the bytes its size needs.");
    }
    model::TextureBody body;
    body.dxgi_format = res.dxgi_format;
    body.mips.push_back(std::move(mip));
    return body;
}

}  // namespace

namespace mated {
// material_api.cpp (material_sidecar.hpp is not this packet's file): bind_body_texture with the added map marked from
// `source`; and a body slot set to a game map by its key, or cleared. Both mark a game material's row first.
Status bind_body_texture_marked(EditorController&, ResourceId material, Symbol64 input, u64 name, model::TextureBody body,
                                std::optional<model::DerivedMark> source, CommandId key);
Status set_body_slot(EditorController&, ResourceId material, Symbol64 input, std::optional<u64> map, CommandId key);
}  // namespace mated

namespace {

// A Document material under the ref's key (a converted game material, or the map's copy of one) keeps its slots in its
// own body; the game's file no longer describes them.
const model::Resource* body_material(const EditorController& c, const codecs::MaterialRef& ref) {
    return detail::g_slots_mutant_refuse_converted ? nullptr : named(c.document(), model::ResourceKind::Material, ref.stock);
}

std::string material_name(const EditorController& c, const model::Resource& r) {
    if (const auto* body = std::get_if<model::MaterialBody>(&r.body); body != nullptr && body->label) return *body->label;
    const std::string known(c.session().names().lookup(static_cast<u64>(r.name)));
    return known.empty() ? std::string("This material") : known;
}

}  // namespace

bool EditorController::texture_bound_elsewhere(ResourceId texture, ResourceId except) const {
    // The picture an import's file gave a slot stays in the project: Reset binds it again.
    if (const model::Resource* picture = model::find_resource(document(), texture)) {
        const std::vector<mated::FileMapRecord>& maps = mated::sidecar(*this).file_maps;
        if (std::ranges::find(maps, static_cast<u64>(picture->name), &mated::FileMapRecord::texture) != maps.end()) return true;
    }
    for (const model::Resource& r : document().resources) {
        if (r.id == except) continue;
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body); edit != nullptr && binds(*edit, texture)) return true;
        if (const auto* material = std::get_if<model::MaterialBody>(&r.body)) {
            for (const model::TextureBinding& b : material->bindings)
                if (b.texture == texture) return true;
        }
    }
    return false;
}

std::optional<u64> EditorController::map_copy_source(u64 name, codecs::InputRole role) const {
    const std::string map = session_.export_map_name();
    for (const u64 stock : map_textures(role)) {
        const Result<keys::MapScopedKey> key = map_copy_key(map, stock);
        if (key.has_value() && static_cast<u64>(key.value().hash) == name) return stock;
    }
    return std::nullopt;
}

TextureSources EditorController::saved_texture_sources() const {
    TextureSources kept;
    for (const TextureSource& s : texture_sources_)
        if (named(document(), model::ResourceKind::Texture, s.texture) != nullptr) kept.push_back(s);
    return kept;
}

Result<EditorController::MaterialSlot> EditorController::material_slot(const codecs::MaterialRef& ref, Symbol64 input) const {
    using Out = Result<MaterialSlot>;
    if (!session_.is_open()) return refused<MaterialSlot>("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    check_material_cache();
    const model::Resource* material = body_material(*this, ref);
    const auto* imported = material != nullptr ? std::get_if<model::MaterialBody>(&material->body) : nullptr;
    if (imported != nullptr && imported->converted_from) imported = nullptr;   // its slots are the game material's
    const std::shared_ptr<const std::vector<u8>> bytes = imported != nullptr ? nullptr : stock_material(ref.stock);
    const std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
    if (!res && imported == nullptr) return refused<MaterialSlot>("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be edited.");
    const std::optional<codecs::ShadersetRowKey> row = material_row(ref.stock);
    if (!row) return refused<MaterialSlot>("MAT.SLOT.NO_ROW", "No static prop in this level draws this material, so its textures can't be changed here.");
    codecs::ColourUse use{};
    const std::vector<codecs::ShaderInputInfo> inputs = row_inputs(*row, use);
    const auto info = std::find_if(inputs.begin(), inputs.end(), [&](const codecs::ShaderInputInfo& i) { return i.name == input; });
    if (info == inputs.end()) return refused<MaterialSlot>("MAT.SLOT.NO_INPUT", "This material's shader has no such texture slot.");

    MaterialSlot slot;
    slot.input = input;
    slot.role = info->role;
    if (imported != nullptr) {
        const auto bound = std::ranges::find(imported->bindings, input, &model::TextureBinding::input_name);
        const auto chosen = std::ranges::find(imported->stock_textures, input, &std::pair<Symbol64, Symbol64>::first);
        const model::Resource* texture = bound != imported->bindings.end() ? model::find_resource(document(), bound->texture) : nullptr;
        if (texture != nullptr) {
            slot.kind = SlotKind::Imported;
            slot.document = texture->id;
            slot.texture = static_cast<u64>(texture->name);
            const auto record = std::ranges::find(texture_sources_, slot.texture, &TextureSource::texture);
            if (record != texture_sources_.end()) {
                slot.source = *record;
                slot.source_state = texture_source_state(*record, std::get_if<model::TextureBody>(&texture->body));
            }
        } else if (chosen != imported->stock_textures.end()) {
            slot.kind = SlotKind::MapTexture;
            slot.texture = static_cast<u64>(chosen->second);
        }
    } else if (Result<codecs::TintBase> own = codecs::tint_base_texture(*res, *info); own.has_value()) {
        slot.texture = own.value().texture;
    }
    if (const model::MaterialEditBody* edit = edit_of(document(), ref.stock)) {
        const auto bound = std::find_if(edit->textures.begin(), edit->textures.end(), [&](const model::TextureBinding& b) { return b.input_name == input; });
        const auto chosen = std::find_if(edit->stock_textures.begin(), edit->stock_textures.end(), [&](const auto& p) { return p.first == input; });
        if (bound != edit->textures.end()) {
            const bool tinted = std::any_of(edit->texture_tints.begin(), edit->texture_tints.end(), [&](const model::TextureTint& t) { return t.input == input; });
            slot.kind = tinted ? SlotKind::Tinted : SlotKind::Imported;
            slot.document = bound->texture;
            const model::Resource* texture = model::find_resource(document(), bound->texture);
            slot.texture = texture != nullptr ? static_cast<u64>(texture->name) : 0;
            if (!tinted) {
                const auto record = std::find_if(texture_sources_.begin(), texture_sources_.end(), [&](const TextureSource& s) { return s.texture == slot.texture; });
                if (record != texture_sources_.end()) {
                    slot.source = *record;
                    slot.source_state = texture_source_state(*record, texture ? std::get_if<model::TextureBody>(&texture->body) : nullptr);
                } else if (const std::optional<u64> stock = map_copy_source(slot.texture, info->role)) {
                    slot.kind = SlotKind::MapTexture;
                    slot.texture = *stock;
                }
            }
        } else if (chosen != edit->stock_textures.end()) {
            slot.kind = SlotKind::MapTexture;
            slot.texture = static_cast<u64>(chosen->second);
        }
    }
    if (!info->overridable) {
        slot.why = "Fixed by the shader.";
    } else if (Result<u32> format = importers::stock_input_format(row->shaderset, row->element, static_cast<u64>(input)); format.has_value()) {
        slot.import_format = format.value();
        slot.census = importers::CensusSlot{row->shaderset, static_cast<u32>(row->element), static_cast<u64>(input)};
    } else {
        // stock_input_format's one refusal spells the input as its hash; the slot names it.
        slot.why = "Input " + shown_symbol(static_cast<u64>(input), &document())
                 + " is not in the texture format census, so its stock format is unknown; import it on a stock row that binds it.";
    }
    return Out(std::move(slot));
}

Result<model::MaterialEditBody> EditorController::slot_edit_base(const codecs::MaterialRef& ref, codecs::EditScope scope) const {
    if (!session_.is_open()) return refused<model::MaterialEditBody>("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (scope != codecs::EditScope::Everywhere) {
        return refused<model::MaterialEditBody>("MAT.SCOPE.ONLY_SELECTED", "A slot change for only the selected props goes to their copy.");
    }
    check_material_cache();
    const std::shared_ptr<const std::vector<u8>> bytes = stock_material(ref.stock);
    if (!bytes) return refused<model::MaterialEditBody>("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be edited.");
    if (named(document(), model::ResourceKind::Material, ref.stock) != nullptr) {
        return refused<model::MaterialEditBody>("MAT.CONVERTED", "This material was converted to a colourable shader, so this slot change does not apply to it. "
                                                                 "Replace its maps instead, or use Undo to go back to the game's own material.");
    }
    Result<model::Sha256> sha = persist::sha256(*bytes);
    if (!sha.has_value()) return carried<model::MaterialEditBody>(sha);
    const model::MaterialEditBody* current = edit_of(document(), ref.stock);
    if (current == nullptr) return model::MaterialEditBody{Symbol64{ref.stock}, sha.value(), {}, {}, {}, {}};
    return detail::carried_edit(*this, *current, ref.stock, *bytes, sha.value());
}

Status EditorController::write_slot(const codecs::MaterialRef& ref, Symbol64 input, model::MaterialEditBody next,
                                    std::optional<std::pair<u64, model::TextureBody>> added, const std::string& label,
                                    std::optional<model::DerivedMark> added_source) {
    ResourceId edit_id{};
    const model::MaterialEditBody* current = edit_of(document(), ref.stock, &edit_id);
    const bool carried_over = current != nullptr && current->base == next.base && current->base_sha != next.base_sha;
    std::vector<persist::ResourceChange> removed;
    if (current != nullptr) {
        for (const model::TextureBinding& b : current->textures)
            if (b.input_name == input && !binds(next, b.texture) && !texture_bound_elsewhere(b.texture, edit_id)) removed.push_back({b.texture, std::nullopt});
    }
    const CommandId key = material_edit_key_ != CommandId{} ? material_edit_key_ : CommandId{0x4000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    const auto take_back = [&](Status failed) {
        if (session_.commands().undo_depth() != depth) session_.commands().undo();
        publish_changes();
        return failed;
    };
    if (added) {
        const u64 name = added->first;
        Result<persist::AuthoredCommand> add = persist::author_resource_add(document(), model::ResourceKind::Texture, static_cast<ResourceNameHash>(name),
                                                                            model::ModelFragment{std::move(added->second)}, label);
        if (added_source && add.has_value() && !detail::g_map_texture_mutant_unmarked) {
            added_source->kind = model::ResourceKind::Texture;
            added_source->name = static_cast<ResourceNameHash>(name);
            std::vector<persist::AuthoredCommand> parts;
            parts.push_back(std::move(add.value()));
            parts.push_back(persist::author_derived_marks(document(), std::span<const model::DerivedMark>(&*added_source, 1), label));
            add = persist::author_compound(std::move(parts), label);
        }
        Status put = apply_grouped(std::move(add), key, label, "texture slot");
        if (!put.ok()) return take_back(put);
        const model::Resource* texture = named(document(), model::ResourceKind::Texture, name);
        if (texture == nullptr) return take_back(blocked("TEX.SLOT.ADD", "The imported texture could not be added."));
        next.textures.push_back({input, texture->id});
    }
    std::ranges::sort(next.stock_textures, [](const auto& a, const auto& b) { return before_signed(a.first, b.first); });
    Status written;
    if (current == nullptr) {
        written = write_material_edit(ref.stock, std::move(next), key, label);
    } else {
        persist::ResourceChange edit{edit_id, std::nullopt};
        const bool copy = static_cast<u64>(next.base) != ref.stock;   // a per-prop copy stays: a derived model draws it by name
        if (copy || !next.params.empty() || !next.textures.empty() || !next.stock_textures.empty() || !next.texture_tints.empty()
            || next.bake_light_output) {
            edit.after = model::ModelFragment{std::move(next)};
        }
        const bool kept = edit.after.has_value();
        removed.insert(removed.begin(), std::move(edit));
        written = apply_grouped(persist::author_resource_set(document(), removed, label), key, label, "texture slot");
        if (carried_over && kept && written.ok()) written.add(detail::carried_notice(*this, ref.stock));
    }
    return written.ok() ? written : take_back(written);
}

std::optional<f32> EditorController::bake_light_output(const codecs::MaterialRef& ref) const {
    const model::MaterialEditBody* edit = edit_of(document(), ref.stock);
    return edit != nullptr ? edit->bake_light_output : std::nullopt;
}

Status EditorController::set_bake_light_output(const codecs::MaterialRef& ref, codecs::EditScope scope, std::optional<f32> output) {
    // A body has no light-output field (MaterialBody, frozen contract); the bake reads a converted material's glow.
    if (const model::Resource* own = body_material(*this, ref)) {
        return blocked("MAT.CONVERTED.BAKE_LIGHT", material_name(*this, *own) + " uses a look you can colour, whose light comes from its own "
                                                   "glow. Change its Glow colour or strength instead, or go back to the game's own material with Undo "
                                                   "to use Light it gives off.");
    }
    Result<model::MaterialEditBody> base = slot_edit_base(ref, scope);
    if (!base.has_value()) return failed(base);
    model::MaterialEditBody next = std::move(base.value());
    next.bake_light_output = output;
    return write_slot(ref, Symbol64{}, std::move(next), std::nullopt, "Light it gives off");
}

namespace {

void forget_input(model::MaterialEditBody& edit, Symbol64 input) {
    std::erase_if(edit.textures, [&](const model::TextureBinding& b) { return b.input_name == input; });
    std::erase_if(edit.stock_textures, [&](const auto& p) { return p.first == input; });
    std::erase_if(edit.texture_tints, [&](const model::TextureTint& t) { return t.input == input; });
}

}  // namespace

Result<EditorController::SlotImport> EditorController::import_slot_file(const fs::path& file, u32 dxgi_format, codecs::InputRole role,
                                                                         std::optional<importers::CensusSlot> census, codecs::BcEncoder* gpu) {
    const std::optional<SourceStamp> stamp = stamp_source(file);
    if (!stamp) return refused<SlotImport>("TEX.IMPORT.READ", "The file " + echo::path_utf8(file) + " can't be read.");
    importers::TextureImportRequest request;
    request.dxgi_format = dxgi_format;
    request.role = role;
    if (importers::detail::import_fix_mutant() != importers::detail::ImportFixMutant::SlotWithoutCensus) request.census_slot = census;
    request.gpu = gpu;
    Result<importers::TextureImportResult> texture = importers::import_texture_file(file, request);
    if (!texture.has_value()) return carried<SlotImport>(texture);
    return SlotImport{file, *stamp, std::move(texture.value())};
}

Status EditorController::replace_material_texture(const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 input, SlotImport imported) {
    if (scope == codecs::EditScope::OnlySelected) {
        return edit_selected_copies(ref, kChangeTexture, [&](const codecs::MaterialRef& copy) { return replace_material_texture(copy, codecs::EditScope::Everywhere, input, imported); });
    }
    if (const model::Resource* own = detail::g_slots_mutant_refuse_converted ? nullptr : named(document(), model::ResourceKind::Material, ref.stock)) {
        // A converted game material, or the map's copy of one: the map binds in the material's own body, and a
        // converted one keeps the game's name and is marked in the same undo step (bind_body_texture, announced).
        const std::string map = edit_map_name();
        const std::string stem = key_stem(imported.file);
        std::optional<u64> name;
        for (u32 n = 0; !name; ++n) {
            Result<keys::MapScopedKey> candidate = importers::imported_texture_key(map, stem, n);
            if (!candidate.has_value()) return blocked("TEX.SLOT.NAME", "This map has no name to file the imported texture under. Name the map first.");
            const u64 hash = static_cast<u64>(candidate.value().hash);
            if (named(document(), model::ResourceKind::Texture, hash) == nullptr) name = hash;
        }
        const u64 body_hash = texture_body_hash(imported.texture.body);
        Status bound = mated::bind_body_texture(*this, own->id, input, *name, std::move(imported.texture.body), CommandId{});
        if (bound.ok() && imported.stamp != SourceStamp{}) {   // Reload finds the file again by the map's name
            std::erase_if(texture_sources_, [&](const TextureSource& s) { return s.texture == *name; });
            texture_sources_.push_back({*name, imported.file, imported.stamp, body_hash});
        }
        return bound;
    }
    Result<MaterialSlot> slot = material_slot(ref, input);
    if (!slot.has_value()) return failed(slot);
    if (!slot.value().why.empty()) return blocked("MAT.SLOT.FIXED", slot.value().why);
    const u32 encoded = imported.texture.body.dxgi_format;
    const bool alpha_alternative = slot.value().census && importers::alpha_format_alternative(*slot.value().census) == encoded;
    bool reencoded = false;
    if (encoded != slot.value().import_format && !alpha_alternative) {
        if (g_mutant_slot_format_refused) return blocked("TEX.SLOT.FORMAT", "The texture was encoded for another slot; import it again for this one.");
        Result<SlotImport> again = import_slot_file(imported.file, slot.value().import_format, slot.value().role, slot.value().census);
        if (!again.has_value()) return failed(again);
        imported = std::move(again.value());
        reencoded = true;
    }
    // A made map (layers, a recipe) has no source file: its pseudo file name is a key, so the message names the material.
    const std::string reencoded_from = imported.stamp != SourceStamp{} ? echo::path_utf8(imported.file.filename())
                                                                        : "the map made for " + foundation::id_name(ref.stock, foundation::IdKind::Material);
    const auto noted = [&](Status status) {
        if (reencoded && status.ok()) {
            status.add({Severity::Info, "TEX.SLOT.REENCODED",
                        "The picture was encoded for another slot, so it was encoded again from " + reencoded_from + " for this one.",
                        {}, {}});
        }
        return status;
    };
    Result<model::MaterialEditBody> base = slot_edit_base(ref, scope);
    if (!base.has_value()) return failed(base);
    const u64 body_hash = texture_body_hash(imported.texture.body);
    // A stamp-less import was made in the editor (install_recipe_texture): there is no file to reload it from.
    const bool from_file = imported.stamp != SourceStamp{};
    const auto remember = [&](u64 texture) {
        std::erase_if(texture_sources_, [&](const TextureSource& s) { return s.texture == texture; });
        if (from_file) texture_sources_.push_back({texture, imported.file, imported.stamp, body_hash});
    };

    const MaterialSlot& now = slot.value();
    if (from_file && now.kind == SlotKind::Imported && now.source && same_file(now.source->file, imported.file)) {
        const model::Resource* texture = model::find_resource(document(), *now.document);
        const auto* body = texture ? std::get_if<model::TextureBody>(&texture->body) : nullptr;
        if (body != nullptr && texture_body_hash(*body) == body_hash) {
            remember(now.texture);
            return {};
        }
        const std::string label = "Reload texture";
        persist::ResourceChange change{*now.document, model::ModelFragment{std::move(imported.texture.body)}};
        const CommandId key = material_edit_key_ != CommandId{} ? material_edit_key_ : CommandId{0x4000'0000'0000'0000ull | ++paste_serial_};
        Status reloaded = apply_grouped(persist::author_resource_set(document(), std::span(&change, 1), label), key, label, "texture reload");
        if (reloaded.ok()) remember(now.texture);
        return noted(std::move(reloaded));
    }

    const std::string map = edit_map_name();
    const std::string stem = key_stem(imported.file);
    std::optional<u64> name;
    for (u32 n = 0; !name; ++n) {
        Result<keys::MapScopedKey> candidate = importers::imported_texture_key(map, stem, n);
        if (!candidate.has_value()) return blocked("TEX.SLOT.NAME", "This map has no name to file the imported texture under. Name the map first.");
        const u64 hash = static_cast<u64>(candidate.value().hash);
        if (named(document(), model::ResourceKind::Texture, hash) == nullptr) name = hash;
    }
    model::MaterialEditBody next = std::move(base.value());
    forget_input(next, input);
    Status written = write_slot(ref, input, std::move(next), std::pair{*name, std::move(imported.texture.body)}, kChangeTexture);
    if (written.ok()) remember(*name);
    return noted(std::move(written));
}

Result<EditorController::SlotImport> EditorController::encode_component_texture(codecs::InputRole role, const fs::path& file) {
    const u32 format = importers::target_texture_format(codecs::Platform::Win10, role, 0);
    if (format == 0) return refused<SlotImport>("TEX.FIELD.FORMAT", "An image can't go in this slot: off a material, a normal map has no texture format to encode to. Put the image in a material's normal slot instead.");
    return import_slot_file(file, format, role);
}

Result<u64> EditorController::import_component_texture(ActorId actor_id, int component_index, FieldId field, codecs::InputRole role,
                                                        const fs::path& file) {
    Result<SlotImport> imported = encode_component_texture(role, file);
    if (!imported.has_value()) return carried<u64>(imported);
    return apply_component_texture(actor_id, component_index, field, std::move(imported.value()));
}

Result<u64> EditorController::apply_component_texture(ActorId actor_id, int component_index, FieldId field, SlotImport imported) {
    cancel_component_preview();
    const model::Actor* actor = session_.commands().editor().actor(actor_id);
    if (actor == nullptr || component_index < 0 || static_cast<std::size_t>(component_index) >= actor->components.size()) {
        return refused<u64>("UI.EDIT.NO_ACTOR", "The edited component is no longer in the level.");
    }
    const model::ComponentInstance& comp = actor->components[static_cast<std::size_t>(component_index)];
    const auto previous = std::find_if(comp.fields.begin(), comp.fields.end(), [&](const auto& f) { return f.first == field; });
    if (previous == comp.fields.end()) return refused<u64>("UI.EDIT.NO_FIELD", "The component does not carry this field.");
    model::FieldValue next = previous->second;
    if (!std::holds_alternative<Symbol64>(next.v) && !std::holds_alternative<u64>(next.v)) {
        return refused<u64>("TEX.FIELD.KIND", "This field does not hold a texture name.");
    }

    const std::string map = edit_map_name();
    const std::string stem = key_stem(imported.file);
    std::optional<u64> name;
    for (u32 n = 0; !name; ++n) {
        Result<keys::MapScopedKey> candidate = importers::imported_texture_key(map, stem, n);
        if (!candidate.has_value()) return refused<u64>("TEX.SLOT.NAME", "This map has no name to file the imported texture under. Name the map first.");
        const u64 hash = static_cast<u64>(candidate.value().hash);
        if (named(document(), model::ResourceKind::Texture, hash) == nullptr) name = hash;
    }
    if (std::holds_alternative<Symbol64>(next.v)) next.v = Symbol64{*name};
    else next.v = *name;

    const std::string label = "Import texture";
    Result<persist::AuthoredCommand> added = persist::author_resource_add(
        document(), model::ResourceKind::Texture, static_cast<ResourceNameHash>(*name), model::ModelFragment{std::move(imported.texture.body)}, label);
    if (!added.has_value()) return carried<u64>(added);
    Result<persist::AuthoredCommand> written =
        persist::author_set_field(actor->id, actor->nodeid, comp.system, comp.instance_name, field, std::move(next), previous->second, label);
    if (!written.has_value()) return carried<u64>(written);
    std::vector<persist::AuthoredCommand> parts;
    if (g_mutant_texture_import_split_undo) {
        const Status alone = apply_authored(std::move(added), "texture import");
        if (!alone.ok()) return carried<u64>(alone);
    } else if (!g_mutant_texture_import_unpackaged) {
        parts.push_back(std::move(added.value()));
    }
    parts.push_back(std::move(written.value()));
    const Status applied = apply_authored(persist::author_compound(std::move(parts), label), "texture import");
    if (!applied.ok()) return carried<u64>(applied);
    return *name;
}

Status EditorController::replace_material_texture_file(const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 input, const fs::path& file) {
    if (const model::Resource* own = detail::g_slots_mutant_refuse_converted ? nullptr : named(document(), model::ResourceKind::Material, ref.stock)) {
        // A Document material's slot format comes from its own body: the game's file no longer describes it.
        Result<RecipeSlotFormat> format = recipe_slot_format(*this, codecs::MaterialRef{ref.stock, own->id}, input);
        if (!format.has_value()) return failed(format);
        Result<SlotImport> imported = import_slot_file(file, format.value().dxgi_format, format.value().role, format.value().census);
        if (!imported.has_value()) return failed(imported);
        return replace_material_texture(ref, scope, input, std::move(imported.value()));
    }
    Result<MaterialSlot> slot = material_slot(ref, input);
    if (!slot.has_value()) return failed(slot);
    if (!slot.value().why.empty()) return blocked("MAT.SLOT.FIXED", slot.value().why);
    Result<SlotImport> imported = import_slot_file(file, slot.value().import_format, slot.value().role, slot.value().census);
    if (!imported.has_value()) return failed(imported);
    return replace_material_texture(ref, scope, input, std::move(imported.value()));
}

Status EditorController::reload_material_texture(const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 input) {
    if (const model::Resource* own = body_material(*this, ref)) {
        const model::Resource* texture = mated::slot_texture(*this, codecs::MaterialRef{ref.stock, own->id}, input);
        const u64 name = texture != nullptr ? static_cast<u64>(texture->name) : 0;
        const auto record = std::find_if(texture_sources_.begin(), texture_sources_.end(), [&](const TextureSource& s) { return name != 0 && s.texture == name; });
        if (record == texture_sources_.end()) {
            return blocked("TEX.SLOT.NO_SOURCE", "This slot's map was not imported from a file this project recorded, so there is nothing to reload. "
                                                 "Use Replace to pick the file.");
        }
        if (record->file.empty()) return not_chosen(*record);
        return replace_material_texture_file(ref, scope, input, record->file);
    }
    Result<MaterialSlot> slot = material_slot(ref, input);
    if (!slot.has_value()) return failed(slot);
    if (const model::Resource* texture = mated::slot_texture(*this, ref, input)) {
        const u64 body = mated::cached_body_hash(*this, *texture);
        const std::vector<mated::RecipeRecord>& recipes = mated::sidecar(*this).recipes;
        if (std::any_of(recipes.begin(), recipes.end(), [&](const mated::RecipeRecord& r) { return r.body == body; })) {
            return blocked("TEX.RECIPE.RELOAD", "This map is made in the editor; edit its layers.");
        }
    }
    if (slot.value().kind != SlotKind::Imported || !slot.value().source) {
        return blocked("TEX.SLOT.NO_SOURCE", "This slot's texture was not imported from a file this project recorded, so there is nothing to reload.");
    }
    if (slot.value().source->file.empty()) return not_chosen(*slot.value().source);
    return replace_material_texture_file(ref, scope, input, slot.value().source->file);
}

Status EditorController::use_map_texture(const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 input, u64 stock_texture) {
    if (scope == codecs::EditScope::OnlySelected) {
        return edit_selected_copies(ref, kChangeTexture, [&](const codecs::MaterialRef& copy) { return use_map_texture(copy, codecs::EditScope::Everywhere, input, stock_texture); });
    }
    if (const model::Resource* own = body_material(*this, ref)) {
        // A body binds a game map by its key, streamed or not, as a conversion's own maps are: no game bytes are copied.
        Result<RecipeSlotFormat> format = recipe_slot_format(*this, codecs::MaterialRef{ref.stock, own->id}, input);
        if (!format.has_value()) return failed(format);
        check_material_cache();
        render::TextureBlobs blobs;
        if (stock_texture == 0 || !corpus_textures().fetch(Symbol64{stock_texture}, blobs)) {
            return blocked("TEX.MAP.MISSING", "That texture is not in the game files this editor reads. Pick another map.");
        }
        return mated::set_body_slot(*this, own->id, input, stock_texture, material_edit_key_);
    }
    Result<MaterialSlot> slot = material_slot(ref, input);
    if (!slot.has_value()) return failed(slot);
    if (!slot.value().why.empty()) return blocked("MAT.SLOT.FIXED", slot.value().why);
    Result<model::MaterialEditBody> base = slot_edit_base(ref, scope);
    if (!base.has_value()) return failed(base);
    render::TextureBlobs blobs;
    if (stock_texture == 0 || !corpus_textures().fetch(Symbol64{stock_texture}, blobs)) {
        return blocked("TEX.MAP.MISSING", "That texture is not in the game files this editor reads.");
    }
    if (slot.value().kind == SlotKind::MapTexture && slot.value().texture == stock_texture) return {};
    model::MaterialEditBody next = std::move(base.value());
    forget_input(next, input);
    const std::string& label = kChangeTexture;
    if (!streams_mips(blobs)) {
        next.stock_textures.emplace_back(input, Symbol64{stock_texture});
        return write_slot(ref, input, std::move(next), std::nullopt, label);
    }
    // A streamed map is bound as a Document copy of its whole chain, which ships fully resident.
    const std::string map = edit_map_name();
    const Result<keys::MapScopedKey> key = map_copy_key(map, stock_texture);
    if (!key.has_value()) return blocked("TEX.MAP.NAME", "This map has no name to file the texture's copy under. Name the map first.");
    const u64 name = static_cast<u64>(key.value().hash);
    if (const model::Resource* shared = named(document(), model::ResourceKind::Texture, name)) {
        next.textures.push_back({input, shared->id});
        return write_slot(ref, input, std::move(next), std::nullopt, label);
    }
    const importers::PackfileFetch fetch = [this](u64 packfile, u32, std::vector<u8>& out) {
        return corpus_textures().fetch_packfile(Symbol64{packfile}, out);
    };
    // The copy holds the game's bytes, so it is marked derived_from the game's texture: publish ships a recipe, not them.
    Result<std::optional<model::DerivedMark>> source = stock_source_mark(*this, model::ResourceKind::Texture, stock_texture);
    if (!source.has_value()) return failed(source);
    Result<model::TextureBody> chain = importers::read_texture_chain(blobs.resource, blobs.sidecar, fetch);
    if (!chain.has_value()) return failed(chain);
    return write_slot(ref, input, std::move(next), std::pair{name, std::move(chain.value())}, label, std::move(source.value()));
}

Status EditorController::reset_material_texture(const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 input) {
    if (scope == codecs::EditScope::OnlySelected) {
        return edit_selected_copies(ref, kResetTexture, [&](const codecs::MaterialRef& copy) { return reset_material_texture(copy, codecs::EditScope::Everywhere, input); });
    }
    if (const model::Resource* own = body_material(*this, ref)) {
        // Reset puts back the game material's own map for this slot's role (albedo, normal...), as the conversion carried it.
        // An import's own material goes back to the picture of its model file.
        const auto* body = std::get_if<model::MaterialBody>(&own->body);
        if (body == nullptr || !body->converted_from) return mated::reset_to_file_map(*this, own->id, input, material_edit_key_);
        check_material_cache();
        const std::shared_ptr<const std::vector<u8>> bytes = stock_material(static_cast<u64>(*body->converted_from));
        const std::optional<codecs::MaterialResource> game = bytes ? decode_material(*bytes) : std::nullopt;
        if (!game) {
            return blocked("MAT.STOCK.MISSING", material_name(*this, *own) + "'s game material is not in the game files this editor reads, so its "
                                                "own map for this slot is unknown. Use Undo, or Replace the map.");
        }
        const codecs::InputRole role = codecs::shader_input_role(static_cast<u64>(input));
        std::optional<u64> map;
        for (const auto& [slot, texture] : game->texture_bindings)
            if (!map && codecs::shader_input_role(slot) == role) map = texture;
        return mated::set_body_slot(*this, own->id, input, map, material_edit_key_);
    }
    Result<model::MaterialEditBody> base = slot_edit_base(ref, scope);
    if (!base.has_value()) return failed(base);
    model::MaterialEditBody next = std::move(base.value());
    const std::size_t before = next.textures.size() + next.stock_textures.size() + next.texture_tints.size();
    forget_input(next, input);
    if (next.textures.size() + next.stock_textures.size() + next.texture_tints.size() == before) return {};
    return write_slot(ref, input, std::move(next), std::nullopt, kResetTexture);
}

Result<std::vector<u8>> EditorController::material_slot_png(const codecs::MaterialRef& ref, Symbol64 input) const {
    Result<MaterialSlot> slot = material_slot(ref, input);
    if (!slot.has_value()) return carried<std::vector<u8>>(slot);
    if (slot.value().document) {
        const model::Resource* texture = model::find_resource(document(), *slot.value().document);
        const auto* body = texture ? std::get_if<model::TextureBody>(&texture->body) : nullptr;
        if (body == nullptr) return refused<std::vector<u8>>("TEX.SLOT.MISSING", "The slot's texture is not in the project. Replace or Reset the slot.");
        return importers::export_texture_png(*body, slot.value().role);
    }
    if (slot.value().texture == 0) return refused<std::vector<u8>>("TEX.SLOT.EMPTY", "This slot samples no texture, so there is nothing to save.");
    Result<model::TextureBody> largest = stock_largest_mip(corpus_textures(), slot.value().texture);
    if (!largest.has_value()) return carried<std::vector<u8>>(largest);
    return importers::export_texture_png(largest.value(), slot.value().role);
}

}  // namespace echo::ui
