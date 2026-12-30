#include <ui/post_process_edit.hpp>

#include <array>
#include <cmath>
#include <cstdio>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/persistence/project.hpp>

namespace echo::ui {
namespace {

using L = render::LookConstants;

struct FieldAccess {
    PostField field;
    f32 (*get)(const L&);
    void (*set)(L&, f32);
};

u32 whole(f32 v) { return static_cast<u32>(std::lround(v)); }

const FieldAccess kFields[] = {
    {{"exposure", "Exposure", PostGroup::Exposure, false, -10.f, 10.f, 0.05f,
      "In stops: +1 doubles the brightness, -1 halves it. Most game levels use 0 or -0.5."},
     [](const L& c) { return c.exposure; }, [](L& c, f32 v) { c.exposure = v; }},
    {{"exposure_offset", "Exposure offset", PostGroup::Exposure, false, -10.f, 10.f, 0.05f,
      "Stops added to Exposure. The game uses the sum of the two."},
     [](const L& c) { return c.exposure_offset; }, [](L& c, f32 v) { c.exposure_offset = v; }},

    {{"tone_type", "Tone curve", PostGroup::ToneCurve, true, 1.f, 3.f, 1.f,
      "Low and High contrast are the game's presets. Custom uses the five curve values below."},
     [](const L& c) { return static_cast<f32>(c.tone_type); }, [](L& c, f32 v) { c.tone_type = whole(v); }},
    {{"curve_a", "Shoulder (A)", PostGroup::ToneCurve, false, 0.001f, 100.f, 0.05f, "Custom curve: how bright highlights roll off."},
     [](const L& c) { return c.stored_A; }, [](L& c, f32 v) { c.stored_A = v; }},
    {{"curve_b", "Linear (B)", PostGroup::ToneCurve, false, 0.001f, 100.f, 0.05f, "Custom curve: the straight middle section."},
     [](const L& c) { return c.stored_B; }, [](L& c, f32 v) { c.stored_B = v; }},
    {{"curve_c", "Linear angle (C)", PostGroup::ToneCurve, false, 0.001f, 100.f, 0.002f, "Custom curve: the slope of the middle section."},
     [](const L& c) { return c.stored_C; }, [](L& c, f32 v) { c.stored_C = v; }},
    {{"curve_d", "Toe (D)", PostGroup::ToneCurve, false, 0.001f, 100.f, 0.05f, "Custom curve: how dark shadows roll off."},
     [](const L& c) { return c.stored_D; }, [](L& c, f32 v) { c.stored_D = v; }},
    {{"curve_w", "White point (W)", PostGroup::ToneCurve, false, 0.001f, 100.f, 0.05f, "Custom curve: the brightness that maps to white."},
     [](const L& c) { return c.stored_W; }, [](L& c, f32 v) { c.stored_W = v; }},

    {{"bloom_strength", "Bloom strength", PostGroup::Bloom, false, 0.f, 10.f, 0.01f,
      "How much glow bright areas add. 0 turns bloom off."},
     [](const L& c) { return c.bloom_magnitude; },
     [](L& c, f32 v) {
         c.bloom_magnitude = v;
         // Every stock look with bloom on also sets the high-quality blur bit.
         if (v > 0.f) c.bloom_flags |= 1u;
     }},
    {{"bloom_exposure", "Bloom exposure", PostGroup::Bloom, false, -20.f, 20.f, 0.05f,
      "The exposure of the image the glow is made from: higher makes more of the picture glow."},
     [](const L& c) { return c.bloom_exposure; }, [](L& c, f32 v) { c.bloom_exposure = v; }},
    {{"bloom_spread", "Bloom spread", PostGroup::Bloom, false, 0.f, 50.f, 0.05f, "How far the glow spreads from bright areas."},
     [](const L& c) { return c.bloom_spread; }, [](L& c, f32 v) { c.bloom_spread = v; }},
    {{"bloom_passes", "Bloom blur passes", PostGroup::Bloom, true, 0.f, 16.f, 1.f, "Blur passes the glow is built with."},
     [](const L& c) { return static_cast<f32>(c.bloom_blur_iterations); },
     [](L& c, f32 v) { c.bloom_blur_iterations = whole(v); }},

    {{"exposure_gate", "Exposure gate (raw)", PostGroup::Advanced, true, 0.f, 65535.f, 1.f,
      "Raw value; what it does is not known. Every game level stores 8188."},
     [](const L& c) { return static_cast<f32>(c.exposure_gate); }, [](L& c, f32 v) { c.exposure_gate = whole(v); }},
};

const std::vector<PostField>& field_list() {
    static const std::vector<PostField> list = [] {
        std::vector<PostField> out;
        for (const FieldAccess& f : kFields) out.push_back(f.field);
        return out;
    }();
    return list;
}

const FieldAccess* access_of(std::string_view id) {
    for (const FieldAccess& f : kFields) {
        if (f.field.id == id) return &f;
    }
    return nullptr;
}

Status refusal(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

Status status_of(std::span<const Diagnostic> diagnostics) {
    return Status(std::vector<Diagnostic>(diagnostics.begin(), diagnostics.end()));
}

}  // namespace

std::span<const PostField> post_fields() noexcept { return field_list(); }

// Points into post_fields(), so a field found by its id is the same object the list hands out.
const PostField* find_post_field(std::string_view id) noexcept {
    for (const PostField& field : field_list()) {
        if (field.id == id) return &field;
    }
    return nullptr;
}

f32 post_value(const render::LookConstants& look, const PostField& field) noexcept {
    const FieldAccess* f = access_of(field.id);
    return f == nullptr ? 0.f : f->get(look);
}

std::string_view tone_curve_name(u32 tone_type) noexcept {
    switch (tone_type) {
    case 1: return "Custom";
    case 2: return "Low contrast";
    case 3: return "High contrast";
    default: return "Other (not editable here)";
    }
}

const PostLook& post_look(const EditorController& c) {
    struct Cache {
        const EditorController* controller{};
        u64                     generation{~u64{0}};
        u64                     revision{~u64{0}};
        bool                    open{};
        PostLook                look;
    };
    static Cache cache;
    const bool open = c.session().is_open();
    if (cache.controller == &c && cache.generation == c.document_generation() && cache.revision == c.edit_revision() &&
        cache.open == open) {
        return cache.look;
    }
    cache = {&c, c.document_generation(), c.edit_revision(), open, {}};
    if (!open) return cache.look;
    const model::Resource* resource = c.look_resource();
    const auto* body = resource == nullptr ? nullptr : std::get_if<model::PostProcessBody>(&resource->body);
    if (body == nullptr) {
        cache.look.state = PostState::GameDefaults;
        cache.look.look = render::engine_default_look();
        return cache.look;
    }
    cache.look.state = render::decode_look_constants(body->raw, cache.look.look, cache.look.error) ? PostState::Own
                                                                                                    : PostState::Unreadable;
    return cache.look;
}

Status set_post_value(EditorController& c, std::string_view field_id, f32 value) {
    if (!c.session().is_open()) return refusal("POST.NO_LEVEL", "Open a level before editing its post-process.");
    const FieldAccess* f = access_of(field_id);
    if (f == nullptr) return refusal("POST.FIELD", "There is no post-process value named '" + std::string(field_id) + "'.");
    if (!std::isfinite(value) || value < f->field.min || value > f->field.max) {
        char range[96];
        std::snprintf(range, sizeof range, "%g to %g", f->field.min, f->field.max);
        return refusal("POST.RANGE", std::string(f->field.label) + " takes " + range + ". The value is unchanged.");
    }
    const model::Resource* resource = c.look_resource();
    const auto* body = resource == nullptr ? nullptr : std::get_if<model::PostProcessBody>(&resource->body);
    if (body == nullptr) {
        return refusal("POST.NO_LOOK", "This level uses the game's default post-process. Choose Customize first.");
    }
    render::LookConstants look;
    std::string           error;
    if (!render::decode_look_constants(body->raw, look, error)) {
        return refusal("POST.UNREADABLE", "This level's post-process cannot be read (" + error + "), so it cannot be edited.");
    }
    if (f->get(look) == value) return {};
    f->set(look, value);
    std::vector<u8> edited;
    if (!render::encode_look_constants(look, body->raw, edited, error)) {
        return refusal("POST.UNWRITABLE", "The edit could not be written (" + error + "). The value is unchanged.");
    }
    if (detail::g_post_mutant == detail::PostMutant::DropEdit) edited = body->raw;
    const std::string label = "Set " + std::string(f->field.label);
    Result<persist::AuthoredCommand> authored =
        persist::author_set_resource_body(resource->id, resource->name, model::PostProcessBody{std::move(edited), body->layout},
                                          model::PostProcessBody{body->raw, body->layout}, label);
    if (!authored.ok()) return status_of(authored.diagnostics());
    return c.submit_command(std::move(authored.value()), label);
}

Status customize_post(EditorController& c) {
    if (!c.session().is_open()) return refusal("POST.NO_LEVEL", "Open a level before customizing its post-process.");
    if (c.look_resource() != nullptr) return refusal("POST.HAS_LOOK", "This level already has its own post-process.");
    const std::array<u8, render::kLookConstantsBytes> defaults = render::engine_default_look_bytes();
    // Named for the resource type, as the stock importer names a level's own look.
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(codecs::post_process_emitter().type));
    Result<persist::AuthoredCommand> authored = persist::author_resource_add(
        c.document(), model::ResourceKind::PostProcessSettings, name,
        model::PostProcessBody{std::vector<u8>(defaults.begin(), defaults.end()), codecs::kNoSpec}, "Customize post-process");
    if (!authored.ok()) return status_of(authored.diagnostics());
    return c.submit_command(std::move(authored.value()), "Customize post-process");
}

}  // namespace echo::ui
