#include "game_level_stage.hpp"

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/scene_emit.hpp>

#include <algorithm>
#include <cstring>
#include <string>

namespace echo {

namespace {
constexpr std::string_view kGameLevelType = "CGameLevelResourceWin10";

SpecId game_level_spec() {
    return codecs::spec_id_of_name(codecs::kGameLevelResourceSpec).value_or(codecs::kNoSpec);
}

void write_own_post_effects(std::vector<u8>& bytes, bool own) {
    if (own) bytes[codecs::kGameLevelFlagsOffset] |= codecs::kOwnPostEffectsBit;
    else bytes[codecs::kGameLevelFlagsOffset] &= static_cast<u8>(~codecs::kOwnPostEffectsBit);
}

Diagnostic refusal(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), std::string(kGameLevelType), {}};
}
// A level whose source carries no CGameLevelResource (from scratch, or an extract without one) still
// needs one: the game will not load a level without it.
void emit_generated_game_level(AssembleCtx& ctx) {
    const auto type = static_cast<ResourceTypeHash>(rad_hash(std::string(kGameLevelType)));
    codecs::ShapeSet shapes;
    // A from-scratch level has no stored shapes, but kit members placed in it carry theirs (K3b).
    Result<codecs::ShapeSet> set = codecs::compose_shape_set(ctx.doc());
    const bool sceneless = !set.ok() && std::all_of(set.diagnostics().begin(), set.diagnostics().end(),
                                                    [](const Diagnostic& d) { return d.code == "GLR.NO_SCENE"; });
    if (set.ok()) shapes = std::move(set.value());
    else if (!sceneless) {
        for (const Diagnostic& d : set.diagnostics()) ctx.report(d);
        return;
    }
    Result<std::vector<u8>> blank = codecs::encode_game_level_resource(codecs::blank_game_level_resource());
    if (!blank.ok()) {
        for (const Diagnostic& d : blank.diagnostics()) ctx.report(d);
        return;
    }
    Result<std::vector<u8>> bytes = codecs::emit_game_level_shapes(ctx.doc(), shapes, blank.value());
    for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
    if (!bytes.ok()) return;
    std::vector<u8> out = std::move(bytes.value());
    write_own_post_effects(out, ctx.doc().level.own_post_effects);

    ctx.pkg().add(type, kSelfNamed, game_level_spec(), out);
    // Stock's +0/+8 id is a random GUID; the level's own hash in +0 keeps it unique per level.
    ctx.pkg().write_identity(type, kSelfNamed, codecs::kGameLevelIdOffset, ctx.doc().identity.self);
    ctx.pkg().write_identity(type, kSelfNamed, codecs::kGameLevelSelfOffset, ctx.doc().identity.self);
    ctx.pkg().write_identity(type, kSelfNamed, codecs::kGameLevelParentOffset, ctx.doc().identity.parent);
    ctx.pkg().write_identity(type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
}
}  // namespace

std::vector<ResourceTypeHash> emit_game_level(std::span<const model::CarriedBlob> carried, AssembleCtx& ctx) {
    const auto type = static_cast<ResourceTypeHash>(rad_hash(std::string(kGameLevelType)));
    const auto blob = std::find_if(carried.begin(), carried.end(), [&](const model::CarriedBlob& b) { return b.file->type == type; });
    if (blob == carried.end()) {
        emit_generated_game_level(ctx);
        return {type};
    }
    const model::CarriedFile& file = *blob->file;
    if (blob->bytes.size() != file.size) {
        ctx.report(refusal("ASM.CARRIED.SIZE", "the carried CGameLevelResource is not the size recorded at import; resolve it through "
                                               "persist::resolve_carried, which checks size and sha256"));
        return {type};
    }

    Result<codecs::ShapeSet> set = codecs::compose_shape_set(ctx.doc());
    for (const Diagnostic& d : set.diagnostics()) ctx.report(d);
    if (!set.ok()) return {type};
    Result<std::vector<u8>> bytes = codecs::emit_game_level_shapes(ctx.doc(), set.value(), blob->bytes);
    for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
    if (!bytes.ok()) return {type};

    // The identity words sit in the struct image, which the emit keeps; a census offset whose bytes moved
    // would re-key the wrong word.
    std::vector<u8>& out = bytes.value();
    write_own_post_effects(out, ctx.doc().level.own_post_effects);
    for (const std::vector<u32>* offsets : {&file.identity_offsets, &file.parent_offsets})
        for (u32 offset : *offsets)
            if (offset + 8ull > out.size() || std::memcmp(out.data() + offset, blob->bytes.data() + offset, 8) != 0) {
                ctx.report(refusal("GLR.EXPORT.IDENTITY", "the CGameLevelResource identity word at " + std::to_string(offset) +
                                                              " is not where the import found it once the shape lists are rewritten; re-import the level"));
                return {type};
            }

    ctx.pkg().add(type, kSelfNamed, game_level_spec(), out);
    for (u32 offset : file.identity_offsets) ctx.pkg().write_identity(type, kSelfNamed, offset, ctx.doc().identity.self);
    for (u32 offset : file.parent_offsets) ctx.pkg().write_identity(type, kSelfNamed, offset, ctx.doc().identity.parent);
    ctx.pkg().write_identity(type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
    return {type};
}

}  // namespace echo
