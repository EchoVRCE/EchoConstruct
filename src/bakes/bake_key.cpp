// The bake keys (BAKE design 4.8): sha256 over a canonical, field-by-field serialisation, so struct
// padding and container capacity never reach a key.
#include <echo/bakes/bake.hpp>

#include <cstring>
#include <string_view>
#include <type_traits>

#include "sha256.hpp"

namespace echo::bakes {
namespace {

class KeyWriter {
public:
    template <class T>
    void scalar(T v) noexcept {
        static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
        u8 le[sizeof(T)];
        std::memcpy(le, &v, sizeof(T));   // x64 is little-endian; floats go in by their bits
        sha_.bytes(le, sizeof(T));
    }
    void text(std::string_view s) noexcept {
        scalar(static_cast<u64>(s.size()));
        sha_.bytes(s.data(), s.size());
    }
    void vec(Vec2 v) noexcept { scalar(v.x), scalar(v.y); }
    void vec(Vec3 v) noexcept { scalar(v.x), scalar(v.y), scalar(v.z); }
    void vec(Vec4 v) noexcept { scalar(v.x), scalar(v.y), scalar(v.z), scalar(v.w); }
    void vec(Quat q) noexcept { scalar(q.x), scalar(q.y), scalar(q.z), scalar(q.w); }
    void rgb(Rgb c) noexcept { scalar(c.r), scalar(c.g), scalar(c.b); }
    void digest(const model::Sha256& d) noexcept { sha_.bytes(d.data(), d.size()); }
    template <class T, class F>
    void list(const std::vector<T>& items, F&& each) {
        scalar(static_cast<u64>(items.size()));
        for (const T& item : items) each(item);
    }
    template <class T>
    void vecs(const std::vector<T>& items) {
        list(items, [this](const T& v) { vec(v); });
    }
    template <class T>
    void scalars(const std::vector<T>& items) {
        scalar(static_cast<u64>(items.size()));
        if (!items.empty()) sha_.bytes(items.data(), items.size() * sizeof(T));
    }
    model::Sha256 finish() noexcept { return sha_.finish(); }

private:
    Sha256Stream sha_;
};

void write_rule(KeyWriter& w, const LightRule& r) {
    w.scalar(r.route);
    w.scalar(r.bounce_in_gi);
}

void write_assignment(KeyWriter& w, const LightAssignment& a) {
    // status and source name the row, not what it does to the bake
    for (const LightRule* r : {&a.directional, &a.secondary_directional, &a.spot, &a.point, &a.punocc_punctual, &a.emissive}) {
        write_rule(w, *r);
    }
    w.list(a.overrides, [&w](const std::pair<u32, LightRule>& o) {
        w.scalar(o.first);
        write_rule(w, o.second);
    });
    w.scalar(a.emissive_scale);
    w.scalar(a.bounces);
    w.scalar(a.ambient);
    w.rgb(a.ambient_radiance);
    w.rgb(a.ground_ratio);
    w.scalar(a.outside_sky_range);
    w.scalar(a.sun_angular_radius_deg);
    w.scalar(a.dirocc_occluders);
    w.scalar(a.punocc);
    // gather has already applied the law to ambient_radiance; written only when set, so older keys are unchanged
    if (a.sky_law != SkyLaw::Uniform) w.scalar(a.sky_law);
}

void write_preset(KeyWriter& w, const BakeInputs& in) {
    w.scalar(in.quality);
    w.scalar(in.preset.texel_samples);
    w.scalar(in.preset.volume_samples);
    w.scalar(in.preset.prefilter_samples);
    w.scalar(static_cast<u8>(in.preset.bc6h));
    w.scalar(in.preset.gi_seed);
    w.scalar(in.preset.gi_smooth_radius);
    w.scalar(static_cast<u8>(in.preset.dilate_gutters));
    // written only when set, so Normal's keys (every earlier Final bake) are unchanged
    if (in.preset.gi_filter_strength != 1.f) w.scalar(in.preset.gi_filter_strength);
    if (in.preset.new_chart_scale != 1.f) w.scalar(in.preset.new_chart_scale);
    if (!in.preset.stitch_seams) w.scalar(u8{0});
    w.scalar(in.bake_volumes);
}

void write_settings(KeyWriter& w, const BakeInputs& in) {
    w.scalar(in.baker_version);
    w.scalar(in.baker_build);
    write_preset(w, in);
}

void write_lighting_data(KeyWriter& w, const BakeInputs& in) {
    w.text(in.level);
    w.text(in.map_name);
    w.scalar(in.corpus_id);
    w.scalar(in.encoding);
    w.list(in.instances, [&w](const BakeInstance& i) {
        w.scalar(i.nodeid);
        w.scalar(i.model);
        for (const auto& row : i.world.m) {
            for (const f32 v : row) w.scalar(v);
        }
        w.scalar(i.first_ref), w.scalar(i.ref_count), w.scalar(i.stock_set), w.scalar(i.flags);
        w.vec(i.chart_scale);
        for (const f32 c : i.colour) w.scalar(c);
        w.scalar(i.light_mask);
        if (i.emission_scale != 1.f) w.scalar(i.emission_scale);   // keys of unscaled inputs stay as they were
    });
    w.list(in.refs, [&w](const MeshRef& r) {
        w.scalar(r.mesh), w.scalar(r.bake_id), w.scalar(r.uv);
        w.vecs(r.source_uv);
        w.scalar(r.occluder);
    });
    w.list(in.meshes, [&w](const BakeMesh& m) {
        w.scalar(m.key), w.scalar(m.vertex_count);
        w.vecs(m.positions), w.vecs(m.normals), w.vecs(m.tangents), w.vecs(m.uv0);
        w.scalars(m.colour0);
        w.scalars(m.indices);
        w.list(m.ranges, [&w](const MaterialRange& r) { w.scalar(r.first_index), w.scalar(r.index_count), w.scalar(r.material); });
        w.scalar(m.reads_lightmap), w.scalar(m.encoding);
    });
    w.list(in.materials, [&w](const BakeMaterial& m) {
        w.scalar(m.key);
        w.scalar(m.albedo_texture), w.rgb(m.albedo_factor);
        w.scalar(m.emissive_texture), w.rgb(m.emissive_factor);
        if (m.own_emission && *m.own_emission != m.emissive_factor) w.text("own-emission"), w.rgb(*m.own_emission);
        w.scalar(m.blend_mode), w.scalar(m.material_type), w.scalar(m.alpha_cutoff), w.scalar(m.alpha_texture), w.scalar(m.two_sided);
        w.scalar(m.casts_shadow);
        w.scalar(m.emissive_vertex_colour);
        w.scalar(m.uv_scale.x), w.scalar(m.uv_scale.y);
        // tagged and written only when set, so the keys of untransformed materials are unchanged
        if (m.uv_offset.x != 0.f || m.uv_offset.y != 0.f) w.text("uv-offset"), w.vec(m.uv_offset);
    });
    w.list(in.textures, [&w](const BakeTexture& t) {
        w.scalar(t.key), w.scalar(t.width), w.scalar(t.height), w.scalar(t.srgb);
        w.scalars(t.rgba8);
    });
    w.list(in.lights, [&w](const BakeLight& l) {
        w.scalar(l.row), w.scalar(l.kind), w.scalar(l.flags), w.scalar(l.usage);
        w.vec(l.position), w.vec(l.direction);
        w.rgb(l.colour), w.scalar(l.intensity), w.scalar(l.range), w.scalar(l.cone);
        write_rule(w, l.rule);
        w.scalar(l.fade_range), w.scalar(l.atten_exponent), w.scalar(l.cone_cos_inner), w.scalar(l.cone_cos_outer);
        w.scalar(l.spot_falloff), w.scalar(l.offset_start), w.scalar(l.offset_dist);
        w.scalar(l.light_mask), w.scalar(l.baked);
    });
    write_assignment(w, in.assignment);
    w.list(in.volumes, [&w](const VolumeSpec& v) {
        w.scalar(v.index);
        w.vec(v.box.pos), w.vec(v.box.rot), w.vec(v.box.half), w.vec(v.step);
        w.scalar(v.nx), w.scalar(v.ny), w.scalar(v.nz);
        w.scalar(v.primary_light_type), w.scalar(v.light_ref), w.scalar(v.shadow_bake), w.scalar(v.ignore_dynamic);
        for (const u8 b : v.row) w.scalar(b);
    });
    w.list(in.visibility_volumes, [&w](const Obb& b) { w.vec(b.pos), w.vec(b.rot), w.vec(b.half); });
    w.scalar(in.stock.set_count);
    w.scalars(in.stock.pool);
    w.list(in.stock.meshes, [&w](const StockLayout::Row& r) { w.scalar(r.bake_id), w.scalar(r.first), w.scalar(r.count); });
    w.scalar(in.stock.texels_per_metre), w.scalar(in.stock.pad_texels);
    w.scalar(in.stock.lit_page), w.scalar(in.stock.page_count);
    if (in.stock_base) w.text("stock-base");   // a selective bake over the game's bake keeps every unowned texel stock
}

model::Sha256 lighting_key(const BakeInputs& in) {
    KeyWriter w;
    w.text("echo.bake.lighting");
    write_settings(w, in);
    write_lighting_data(w, in);
    return w.finish();
}

}  // namespace

model::Sha256 gather_data_key(const BakeInputs& in) {
    KeyWriter w;
    w.text("echo.fit.gather_data");
    write_preset(w, in);
    write_lighting_data(w, in);
    return w.finish();
}

// Names the stock bake of a level, which the probes were captured over while the lightmap is stock,
// by the stock chart tables it shipped with.
model::Sha256 stock_lighting_id(const BakeInputs& in) {
    KeyWriter w;
    w.text("echo.bake.stock");
    w.text(in.level);
    w.scalar(in.corpus_id);
    w.scalar(in.stock.set_count);
    w.scalars(in.stock.pool);
    w.list(in.stock.meshes, [&w](const StockLayout::Row& r) { w.scalar(r.bake_id), w.scalar(r.first), w.scalar(r.count); });
    return w.finish();
}

BakeKeys bake_keys(const BakeInputs& in) {
    BakeKeys keys;
    keys.lighting = lighting_key(in);
    KeyWriter w;
    // ".tables": the artifacts carry the probe tables since S1b, so entries holding the sidecar alone miss.
    w.text("echo.bake.probes.tables");
    write_settings(w, in);
    w.digest(in.stock_state.lightmap_is_stock ? stock_lighting_id(in) : keys.lighting);
    w.rgb(in.probe_look.world_ambient);
    w.scalar(in.probe_look.emissive_look_scale);
    for (const f32 word : in.probe_look.captured_words) w.scalar(word);
    if (in.backdrop != 0) w.scalar(in.backdrop);   // an untouched backdrop keeps the keys cached before it counted
    w.list(in.probes, [&w](const ProbeSpec& p) {
        w.scalar(p.index);
        w.vec(p.position);
    });
    w.list(in.probe_parallax, [&w](const Obb& box) {   // the bounding-box rows the tables ship
        w.vec(box.pos);
        w.vec(box.rot);
        w.vec(box.half);
    });
    keys.probes = w.finish();
    return keys;
}

}  // namespace echo::bakes
