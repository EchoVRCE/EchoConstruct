// canvas_bind_tests (UI_GIZMOS U4, design §8.6, §11.2): arena's Override canvases on their receivers' meshes,
// in the D3D12 preview on WARP, through the game's own route (canvas_bind.hpp).
//
//   canvas_bind_tests [--out <dir>] [--level <name>] [--mutant component-placements]
//
//   --mutant component-placements   hands the bind U0's raw placements (component indices on the actor)
//                                   instead of the scene's placements; the receivers then bind nothing.
//   --mutant no-shared              CSharedCanvasUICR rows bind nothing.
//   --no-game-ui-env                runs under ECHO_NO_GAME_UI=1: the first frame binds no canvas.
//   --mutant first-instance         ECHO_CANVAS_BIND_FIRST_INSTANCE=1: a batch takes its first placement's canvas.
//   --mutant receiver-markers       ECHO_PREVIEW_RECEIVER_MARKERS=1: a canvas receiver's marker cube is drawn over its canvas.
//   --mutant shown-all              ECHO_CANVAS_BIND_SHOWN_ALL=1: every receiver hides its marker, shown on its mesh or not.
//   --mutant no-lighting            loads no lightmaps: the frame is display-referred, so no receiver draws its canvas.
//   --mutant world-off              ECHO_CANVAS_WORLD_OFF=1: no Free World canvas is drawn in the world.
//   --mutant button-own-script      ECHO_SCENE_BUTTON_OWN_SCRIPT_ONLY=1: a script on a button's ancestor is ignored.
//   --mutant script-placed-fold-skipped  the script-placed buttons are never hidden before the fold is measured.
//   --mutant held-face-off          ECHO_CANVAS_HELD_FACE_OFF=1: no receiver shows a screen held in an unsampled input.
//   --mutant page-switch-off        ECHO_PAGE_PICKS_OFF=1: the bind ignores page picks, so the page switcher shows nothing new.
//   --mutant screen-surface-hidden  ECHO_SCENE_SCREEN_SURFACE_HIDDEN=1: a canvas receiver's model stays hidden at rest.
// The test target defines these on the command line; the renderer's d3d12_util.hpp defines them itself.
#undef WIN32_LEAN_AND_MEAN
#undef NOMINMAX
#include "../src/renderer/internal/d3d12_util.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/model_rest.hpp>
#include <echo/codecs/material_law.hpp>
#include <echo/codecs/tt_font.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/renderer/canvas_bind.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <echo/renderer/canvas_raster.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/assembler/canvas_stage.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/screen_buttons.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/script_module.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/canvas_set.hpp>
#include <ui/controller.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/screen_model.hpp>
#include <ui/script_instances.hpp>
#include <ui/capture_cli.hpp>
#include <ui/mesh_source.hpp>
#include <ui/session.hpp>
#include "test_paths.hpp"

namespace fs = std::filesystem;
using namespace echo;
using render::CanvasQuads;

namespace {

int         g_checks = 0, g_failures = 0;
std::string g_mutant;
bool        g_no_game_ui_env = false;

bool check(bool ok, const std::string& what) {
    ++g_checks;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failures;
    return ok;
}

constexpr u64 kScoreboardTexture = 0x88BAA62CCCB7B55Cull;   // the scoreboard model's layer0_emissive_map placeholder
constexpr u64 kTeamBoardCanvas = 0xE13CCF2AC0C2C968ull;     // ORANGE TEAM / BLUE TEAM
constexpr u64 kPlaceholderCard = 0x34DFBE67E4424F76ull;
constexpr u64 kScorePanelCanvases[] = {0xA48AAEEEA097D314ull, 0xE07D942ABCBF908Dull};   // mp_score_blue / mp_score_red
constexpr u64 kTimerCanvas = 0x3BFDAB0320F28174ull;   // the game clock between the score panels

std::string hex(u64 v) {
    char s[24];
    std::snprintf(s, sizeof s, "%016llx", static_cast<unsigned long long>(v));
    return s;
}

std::vector<u8> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::map<u64, fs::path> index_dir(const fs::path& dir) {
    std::map<u64, fs::path> out;
    std::error_code         ec;
    for (const fs::directory_entry& e : fs::directory_iterator(dir, ec)) {
        const std::string stem = e.path().stem().string();
        u64 value = 0;
        if (stem.starts_with("0x") && std::from_chars(stem.data() + 2, stem.data() + stem.size(), value, 16).ec == std::errc{}) out.emplace(value, e.path());
        else out.emplace(static_cast<u64>(rad_hash(stem)), e.path());
    }
    return out;
}

// The main extract, then the second one (the glyph atlases ship in the second).
class ChainedTextures final : public render::TextureProvider {
public:
    ChainedTextures() : a_(test::corpus_dir()), b_(test::corpus2_dir()) {}
    bool fetch(Symbol64 asset, render::TextureBlobs& out) override { return a_.fetch(asset, out) || b_.fetch(asset, out); }
    bool fetch_packfile(Symbol64 asset, std::vector<u8>& out) override { return a_.fetch_packfile(asset, out) || b_.fetch_packfile(asset, out); }

private:
    ui::CorpusTextureProvider a_, b_;
};

struct Corpus {
    std::map<u64, codecs::UiCanvas> canvases;
    std::map<u64, codecs::TtFont>   fonts;
    std::map<u64, fs::path>         shaders;
    ChainedTextures                 textures;
    std::vector<u8>                 ui_font;

    render::CanvasRasterSources sources() {
        render::CanvasRasterSources s;
        s.textures = &textures;
        s.shader = [this](u64 symbol, std::vector<u8>& out) {
            const auto it = shaders.find(symbol);
            if (it == shaders.end()) return false;
            out = read_file(it->second);
            return !out.empty();
        };
        s.ui_font_ttf = ui_font;
        return s;
    }
    std::shared_ptr<const CanvasQuads> layout(u64 symbol) const {
        const auto it = canvases.find(symbol);
        if (it == canvases.end()) return nullptr;
        render::CanvasFonts    fonts_of{[this](u64 s) -> const codecs::TtFont* { const auto f = fonts.find(s); return f == fonts.end() ? nullptr : &f->second; }};
        render::CanvasChildren children{[this](u64 s) -> const codecs::UiCanvas* { const auto c = canvases.find(s); return c == canvases.end() ? nullptr : &c->second; }};
        Result<CanvasQuads> r = render::layout_canvas(it->second, fonts_of, children);
        if (!r.ok()) return nullptr;
        auto q = std::make_shared<CanvasQuads>(std::move(r.value()));
        q->canvas = symbol;
        return q;
    }
};

// The scene placements an actor draws: its actor-indexed one and any appended after the prefix.
std::vector<u32> scene_placements(const render::SceneData& scene, ActorId actor) {
    std::vector<u32> out;
    const auto it = std::find(scene.actor_ids.begin(), scene.actor_ids.end(), actor);
    if (it == scene.actor_ids.end()) return out;
    const u32 index = static_cast<u32>(it - scene.actor_ids.begin());
    for (u32 p = 0; p < scene.placement_actor.size(); ++p)
        if (scene.placement_actor[p] == index) out.push_back(p);
    return out;
}

// Every texture slot of the batch's (shaderset, element), resolved by the InitShaderInputs rule (the element's
// default, overridden by the material's binding when not an engine resource), then the material's own bindings.
// `*` marks where `texture` is bound; of the material's bindings only those are listed.
void print_texture_slots(const render::MaterialSources& sources, const render::MaterialScene& materials, const render::MeshBatch& batch, u32 b, u64 texture) {
    const codecs::MaterialResource* material = sources.materials != nullptr ? sources.materials->resource(static_cast<Symbol64>(batch.material)) : nullptr;
    const render::BatchPass* pass = b < materials.batch_pass.size() ? &materials.batch_pass[b] : nullptr;
    const render::ShaderSetElement* element =
        pass != nullptr && pass->key_set != 0 && sources.link != nullptr ? sources.link->resolve_element(pass->key_set, pass->key_element) : nullptr;
    std::printf("        shaderset %s element %u: %zu inputs; material %s, %zu bindings, overrides %d\n", hex(pass != nullptr ? pass->key_set : 0).c_str(),
                pass != nullptr ? pass->key_element : 0u, element != nullptr ? element->inputs.size() : std::size_t{0}, material != nullptr ? "decoded" : "missing",
                material != nullptr ? material->texture_bindings.size() : std::size_t{0}, material != nullptr && material->overrides_textures());
    if (element != nullptr)
        for (const render::ShaderInput& input : element->inputs) {
            u64 asset = input.textureassetid;
            const u64* hit = material != nullptr && input.engineresource == 0 ? material->find_texture(input.inputname) : nullptr;
            if (hit != nullptr) asset = *hit;
            std::printf("        %c input %s stage %u slot %u layer %u type %u: %s (%s)\n", asset == texture ? '*' : ' ', hex(input.inputname).c_str(), input.stage,
                        input.slot, input.layer, input.type, hex(asset).c_str(), hit != nullptr ? "material" : "shaderset default");
        }
    if (material == nullptr) return;
    u32 held = 0;
    for (const auto& [name, asset] : material->texture_bindings)
        if (asset == texture) {
            ++held;
            std::printf("        * binding %s: %s\n", hex(name).c_str(), hex(asset).c_str());
        }
    if (held == 0) std::printf("        none of the material's %zu bindings holds %s\n", material->texture_bindings.size(), hex(texture).c_str());
}

// The assets a batch draws in the two slots the preview asks the bind about.
struct BatchSlots {
    u64  base{}, emissive{};
    bool law_emissive{};
};
// Whether the batch samples `texture` in one of its pass maps (layered emissive maps among them).
bool pass_map_holds(const render::MaterialScene& m, u32 b, u64 texture) {
    const render::MaterialScene::CanvasSlots slots = m.canvas_slots(b);
    return std::any_of(slots.begin() + 2, slots.end(), [&](u32 t) { return t < m.textures.size() && m.textures[t].asset == texture; });
}

BatchSlots slots_of(const render::MaterialScene& m, u32 b) {
    BatchSlots s;
    const auto asset = [&](u32 t) { return t != render::MaterialScene::kNoTexture && t < m.textures.size() ? m.textures[t].asset : u64{0}; };
    if (b < m.batch_texture.size()) s.base = asset(m.batch_texture[b]);
    if (b < m.batch_emissive_texture.size()) s.emissive = asset(m.batch_emissive_texture[b]);
    if (b < m.batch_law.size()) s.law_emissive = (m.batch_law[b].flags & codecs::kLawHasEmissive) != 0u;
    return s;
}

// Faces the drawn instance along its largest triangle's normal, far enough back to frame the whole mesh.
// fill: narrows the view so the mesh fills it from however far back the camera stands.
std::optional<render::FlyCamera> camera_facing(const render::MeshScene& mesh, u32 b, u32 instance, f32 distance, f32 radius_scale = 1.6f,
                                               bool fill = false, const Vec3* from_side = nullptr) {
    const render::MeshBatch&   batch = mesh.batches[b];
    const render::GpuInstance& inst = mesh.instances[instance];
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f}, best_n{};
    f32  best_area = 0.f;
    for (u32 tri = 0; tri + 3 <= batch.index_count; tri += 3) {
        Vec3 v[3];
        for (u32 k = 0; k < 3; ++k) {
            const f32* p = mesh.vertices[static_cast<std::size_t>(batch.base_vertex + static_cast<i64>(mesh.indices[batch.first_index + tri + k]))].pos;
            const f32* w = inst.world;
            v[k] = {w[0] * p[0] + w[1] * p[1] + w[2] * p[2] + w[3], w[4] * p[0] + w[5] * p[1] + w[6] * p[2] + w[7], w[8] * p[0] + w[9] * p[1] + w[10] * p[2] + w[11]};
            lo = {std::min(lo.x, v[k].x), std::min(lo.y, v[k].y), std::min(lo.z, v[k].z)};
            hi = {std::max(hi.x, v[k].x), std::max(hi.y, v[k].y), std::max(hi.z, v[k].z)};
        }
        const Vec3 e1{v[1].x - v[0].x, v[1].y - v[0].y, v[1].z - v[0].z}, e2{v[2].x - v[0].x, v[2].y - v[0].y, v[2].z - v[0].z};
        const Vec3 n{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
        const f32  len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        if (len > best_area) {
            best_area = len;
            best_n = {n.x / len, n.y / len, n.z / len};
        }
    }
    if (best_area < 1e-6f) return std::nullopt;
    const Vec3 centre{(lo.x + hi.x) / 2.f, (lo.y + hi.y) / 2.f, (lo.z + hi.z) / 2.f};
    if (from_side != nullptr
        && best_n.x * (from_side->x - centre.x) + best_n.y * (from_side->y - centre.y) + best_n.z * (from_side->z - centre.z) < 0.f)
        best_n = {-best_n.x, -best_n.y, -best_n.z};
    const f32  radius = std::sqrt((hi.x - lo.x) * (hi.x - lo.x) + (hi.y - lo.y) * (hi.y - lo.y) + (hi.z - lo.z) * (hi.z - lo.z)) / 2.f;
    const f32  back = std::max(distance, radius * radius_scale);
    render::FlyCamera c;
    c.eye = {centre.x + best_n.x * back, centre.y + best_n.y * back, centre.z + best_n.z * back};
    c.look_at(centre);
    if (fill) c.fovy = std::min(c.fovy, 2.f * std::atan(radius * 0.6f / back));
    return c;
}

// Frames every listed (batch, instance) together, looking along `facing`'s largest-triangle normal turned toward
// `from_side` (the arena's middle, where players watch the board from).
std::optional<render::FlyCamera> camera_framing(const render::MeshScene& mesh, std::span<const std::pair<u32, u32>> parts, std::pair<u32, u32> facing,
                                                const Vec3& from_side) {
    const std::optional<render::FlyCamera> facing_cam = camera_facing(mesh, facing.first, facing.second, 1.f, 1.6f, false, &from_side);
    if (!facing_cam || parts.empty()) return std::nullopt;
    Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    for (const auto& [b, instance] : parts) {
        const render::MeshBatch&   batch = mesh.batches[b];
        const f32*                 w = mesh.instances[instance].world;
        for (u32 k = 0; k < batch.index_count; ++k) {
            const f32* p = mesh.vertices[static_cast<std::size_t>(batch.base_vertex + static_cast<i64>(mesh.indices[batch.first_index + k]))].pos;
            const Vec3 v{w[0] * p[0] + w[1] * p[1] + w[2] * p[2] + w[3], w[4] * p[0] + w[5] * p[1] + w[6] * p[2] + w[7], w[8] * p[0] + w[9] * p[1] + w[10] * p[2] + w[11]};
            lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
            hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
        }
    }
    const Vec3 centre{(lo.x + hi.x) / 2.f, (lo.y + hi.y) / 2.f, (lo.z + hi.z) / 2.f};
    const f32  radius = std::sqrt((hi.x - lo.x) * (hi.x - lo.x) + (hi.y - lo.y) * (hi.y - lo.y) + (hi.z - lo.z) * (hi.z - lo.z)) / 2.f;
    Vec3       dir{facing_cam->eye.x - centre.x, facing_cam->eye.y - centre.y, facing_cam->eye.z - centre.z};
    const f32 len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (len < 1e-6f) return std::nullopt;
    dir = {dir.x / len, dir.y / len, dir.z / len};
    render::FlyCamera c;
    const f32 back = radius * 1.15f / std::tan(c.fovy / 2.f);
    c.eye = {centre.x + dir.x * back, centre.y + dir.y * back, centre.z + dir.z * back};
    c.look_at(centre);
    return c;
}

// Mip 0 of a canvas RT (PIXEL_SHADER_RESOURCE between frames) on its own queue, RGBA8 as stored.
std::optional<render::CapturedFrame> read_canvas_rt(ID3D12Resource* rt) {
    using render::dx::Com;
    Com<ID3D12Device> device;
    if (rt == nullptr || FAILED(rt->GetDevice(IID_PPV_ARGS(device.put())))) return std::nullopt;
    const D3D12_RESOURCE_DESC desc = rt->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT   rows = 0;
    UINT64 row_bytes = 0, total = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, &rows, &row_bytes, &total);
    const D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = total;
    buf.Height = buf.DepthOrArraySize = buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    Com<ID3D12Resource>            staging;
    Com<ID3D12CommandQueue>        queue;
    Com<ID3D12CommandAllocator>    allocator;
    Com<ID3D12GraphicsCommandList> list;
    Com<ID3D12Fence>               fence;
    if (FAILED(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(staging.put())))
        || FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(queue.put())))
        || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put())))
        || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr, IID_PPV_ARGS(list.put())))
        || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put()))))
        return std::nullopt;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {rt, 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst{staging.get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = layout;
    D3D12_TEXTURE_COPY_LOCATION src{rt, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    if (FAILED(list->Close())) return std::nullopt;
    ID3D12CommandList* lists[]{list.get()};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence.get(), 1);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    fence->SetEventOnCompletion(1, done);
    WaitForSingleObject(done, INFINITE);
    CloseHandle(done);
    render::CapturedFrame f;
    f.width = static_cast<u32>(desc.Width);
    f.height = desc.Height;
    f.rgba.resize(static_cast<std::size_t>(desc.Width) * desc.Height * 4);
    u8* mapped = nullptr;
    if (FAILED(staging->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return std::nullopt;
    for (UINT y = 0; y < rows; ++y) std::memcpy(&f.rgba[y * desc.Width * 4], mapped + y * layout.Footprint.RowPitch, desc.Width * 4);
    staging->Unmap(0, nullptr);
    return f;
}

u64 bytes_differing(const render::CapturedFrame& a, const render::CapturedFrame& b) {
    u64 n = 0;
    for (std::size_t i = 0; i < a.rgba.size() && i < b.rgba.size(); ++i) n += a.rgba[i] != b.rgba[i];
    return n;
}

// Loads `doc` as the editor loads a level: without its lighting the frame is display-referred and no
// emissive, the receivers' only term, is drawn (scene.hlsl radiance_frame).
bool load_level(render::PreviewRenderer& renderer, ui::EditorSession& session, const model::Document& doc, ui::ViewportAssets& assets) {
    renderer.set_asset_sources({});
    bool ok = renderer.set_scene(render::build_scene(doc, 1)).ok();
    const render::MeshScene mesh = render::build_mesh_scene(renderer.scene(), assets.mesh_sources());
    ok = ok && renderer.set_mesh_scene(mesh).ok();
    render::LightmapScene lightmaps = ui::build_level_lightmaps(session.corpus(), session.settings().level_name, doc, renderer.scene(), mesh);
    if (g_mutant == "no-lighting") lightmaps = {};
    const bool gi_live = lightmaps.active();
    ok = ok && (gi_live || g_mutant == "no-lighting") && renderer.set_lightmap_scene(std::move(lightmaps)).ok()
         && ui::apply_default_look(doc, gi_live, renderer).ok();
    ok = ok && renderer.set_material_scene(render::build_material_scene(mesh, assets.material_sources())).ok();
    renderer.set_asset_sources({assets.mesh_sources(), assets.material_sources()});
    return ok;
}

// --mutant strip-overrides: the oracle before the fix, the level with its CTextureOverrideCR rows stripped. That
// changes each receiver actor's component set, so its marker's class and colour, and must fail the main comparison.
model::Document without_texture_overrides(const model::Document& doc) {
    CsNameHash override_system{};
    for (const codecs::CrEmitter& emitter : codecs::cr_emitters())
        if (emitter.type_name == "CTextureOverrideCRWin10") override_system = emitter.system;
    model::Document stripped = doc;
    for (model::Actor& actor : stripped.actors)
        std::erase_if(actor.components, [&](const model::ComponentInstance& c) { return c.system == override_system; });
    return stripped;
}

// With Game UI off and no canvas set the frame is main's (with a set, its receivers show the neutral surface): a second renderer loads the level as main saw it, and every view
// matches byte for byte under both settings of the unscripted switch.
void game_ui_off_is_main(render::PreviewRenderer& renderer, ui::EditorSession& session, ui::ViewportAssets& assets, u32 board_batch,
                         const std::vector<render::FlyCamera>& views, const fs::path& out_dir, const std::string& level) {
    auto created = render::PreviewRenderer::create(render::PreviewOptions{});
    if (!check(created.ok(), "a second renderer for main's frame")) return;
    render::PreviewRenderer& as_main = *created.value();
    // The same document classified as main did: no canvas receiver. Its CTextureOverrideCR rows stay, as they did
    // for main, so every actor keeps its component set and its marker's class.
    _putenv_s("ECHO_SCENE_NO_CANVAS_RECEIVERS", "1");
    const bool loaded = g_mutant == "strip-overrides" ? load_level(as_main, session, without_texture_overrides(session.document()), assets)
                                                      : load_level(as_main, session, session.document(), assets);
    _putenv_s("ECHO_SCENE_NO_CANVAS_RECEIVERS", "");
    if (!check(loaded, level + " loads as main saw it")) return;
    check(as_main.scene().instance_model_rows_canvas == 0 && renderer.scene().instance_model_rows_canvas > 0,
          "main's load classifies no canvas receiver, ours " + std::to_string(renderer.scene().instance_model_rows_canvas));
    as_main.set_game_ui(false);
    for (const bool unscripted : {false, true}) {
        renderer.set_unscripted_instance_models(unscripted);
        as_main.set_unscripted_instance_models(unscripted);
        for (std::size_t v = 0; v < views.size(); ++v) {
            for (u32 f = 0; f < 10; ++f) {
                (void)renderer.capture(views[v], 320, 180);
                (void)as_main.capture(views[v], 320, 180);
            }
            Result<render::CapturedFrame> ours = renderer.capture(views[v], 960, 540, render::CaptureOptions{true, true});
            Result<render::CapturedFrame> theirs = as_main.capture(views[v], 960, 540);
            u64 board_pixels = 0;
            if (ours.ok())
                for (u32 id : ours.value().draw_ids) board_pixels += id == board_batch + 1;
            const u64 differ = ours.ok() && theirs.ok() ? bytes_differing(ours.value(), theirs.value()) : ~0ull;
            const std::string name = "view " + std::to_string(v) + (unscripted ? " with unscripted meshes" : "");
            std::printf("      Game UI off, %s: the scoreboard's mesh covers %llu pixels\n", name.c_str(), static_cast<unsigned long long>(board_pixels));
            check(differ == 0, "with Game UI off, " + name + " is main's frame (" + std::to_string(differ) + " bytes differ)");
            if (differ != 0 && ours.ok() && theirs.ok() && !out_dir.empty()) {
                (void)ui::write_png_file(out_dir / ("bind_" + level + "_ui_off_" + std::to_string(v) + ".png"), ours.value());
                (void)ui::write_png_file(out_dir / ("bind_" + level + "_main_" + std::to_string(v) + ".png"), theirs.value());
            }
        }
    }
    renderer.set_unscripted_instance_models(render::kPreviewUnscriptedInstanceModelsByDefault);
}

bool is_world_draw(const render::CanvasSet& set, const render::CanvasDraw& d) {
    if (d.mode != render::CanvasDrawMode::Free || d.placement != render::CanvasDrawPlacement::World || d.canvas >= set.canvases.size()) return false;
    const CanvasQuads* q = set.canvases[d.canvas].get();
    return q != nullptr && (q->header_mode == render::kCanvasModeWorld || q->header_mode == render::kCanvasModeWorldRt);
}

// The canvas's inked part in uv (vertices with alpha), the whole canvas when nothing is inked. A 1920x78 strip with
// one short word framed whole leaves the word a few dozen pixels.
void inked_uv_bounds(const CanvasQuads& q, f32 lo[2], f32 hi[2]) {
    lo[0] = lo[1] = 1.f;
    hi[0] = hi[1] = 0.f;
    const f32 size[2]{static_cast<f32>(q.width), static_cast<f32>(q.height)};
    for (const render::gui::GuiQuad& quad : q.quads)
        for (const render::gui::GuiVertex& v : quad.corners) {
            if ((v.color >> 24) == 0) continue;
            for (int a = 0; a < 2; ++a) {
                const f32 t = std::clamp(v.position[a] / size[a], 0.f, 1.f);
                lo[a] = std::min(lo[a], t);
                hi[a] = std::max(hi[a], t);
            }
        }
    if (lo[0] >= hi[0] || lo[1] >= hi[1]) lo[0] = lo[1] = 0.f, hi[0] = hi[1] = 1.f;
}

// Free World canvases (header mode 3 or 4) drawn as quads in the world: each one is framed from its front and
// captured with and without the world draws; the set's RTs must not render again while nothing is edited.
void world_checks(render::PreviewRenderer& renderer, render::CanvasBind& bind, render::CanvasRaster& raster,
                  const std::shared_ptr<render::CanvasSet>& set, const std::string& level, const fs::path& out_dir) {
    u32 world_draws = 0;
    for (const render::CanvasDraw& d : set->draws) {
        if (!is_world_draw(*set, d)) continue;
        ++world_draws;
        const CanvasQuads& q = *set->canvases[d.canvas];
        std::printf("      world canvas %s: mode %u, %.0fx%.0f, pivot %.2f %.2f, at %.2f %.2f %.2f, scale %.3f..%.3f, pixels %.1f, %zu quads\n",
                    hex(q.canvas).c_str(), q.header_mode, q.authored[0], q.authored[1], q.pivot[0], q.pivot[1], d.world.m[0][3], d.world.m[1][3],
                    d.world.m[2][3], d.scale_min, d.scale_max, d.pixels, q.quads.size());
    }
    if (level != "mpl_arena_a" && world_draws == 0) return;
    if (!check(world_draws > 0, level + " has Free World canvases with header mode 3 or 4 (" + std::to_string(world_draws) + ")")) return;

    render::FlyCamera start;
    start.eye = {0.f, 6.f, 0.f};
    start.look_at({0.f, 4.f, 40.f});
    for (u32 f = 0; f < 3; ++f) (void)renderer.capture(start, 320, 180);
    if (g_no_game_ui_env) {
        check(bind.world_quads().empty() && bind.stats().world_drawn == 0, "with ECHO_NO_GAME_UI=1 no Free World canvas is drawn in the world");
        return;
    }
    const std::vector<render::CanvasWorldQuad> quads(bind.world_quads().begin(), bind.world_quads().end());
    if (!check(quads.size() == world_draws, "every Free World canvas is placed (" + std::to_string(quads.size()) + " of " + std::to_string(world_draws) + ")")) return;

    auto without = std::make_shared<render::CanvasSet>(*set);
    for (render::CanvasDraw& d : without->draws)
        if (is_world_draw(*without, d)) d.placement = render::CanvasDrawPlacement::Unplaced;

    // As the game sees it: no editor layers, so no marker cube hides a canvas at its own actor's origin.
    renderer.set_view_layers(0);
    std::set<u64> framed;
    u32 drawn_panels = 0;
    std::vector<u64> covered_panels;
    for (const render::CanvasWorldQuad& wq : quads) {
        const render::CanvasDraw& d = set->draws[wq.draw];
        const u64 canvas = set->canvases[d.canvas]->canvas;
        const Vec3 c0 = wq.corners[0], c1 = wq.corners[1], c3 = wq.corners[3];
        const Vec3 across = render::vec3_sub(c1, c0), down = render::vec3_sub(c3, c0);
        const Vec3 front = render::vec3_normalize(render::vec3_cross(down, across));   // the canvas's +z
        const Vec3 centre{(c1.x + c3.x) / 2.f, (c1.y + c3.y) / 2.f, (c1.z + c3.z) / 2.f};
        std::printf("      world quad %s: centre %.2f %.2f %.2f, %.2f m x %.2f m, front %.2f %.2f %.2f\n", hex(canvas).c_str(), centre.x, centre.y,
                    centre.z, render::vec3_length(across), render::vec3_length(down), front.x, front.y, front.z);
        if (!framed.insert(canvas).second) continue;
        // The inked part fills the 960x540 frame.
        f32 lo[2], hi[2];
        inked_uv_bounds(*set->canvases[d.canvas], lo, hi);
        const Vec3 inked = render::vec3_add(c0, render::vec3_add(render::vec3_scale(across, (lo[0] + hi[0]) / 2.f),
                                                                 render::vec3_scale(down, (lo[1] + hi[1]) / 2.f)));
        render::FlyCamera view;
        const f32 tan_half_y = std::tan(view.fovy / 2.f), tan_half_x = tan_half_y * 960.f / 540.f;
        const f32 fit_x = render::vec3_length(across) * (hi[0] - lo[0]) / 2.f / tan_half_x;
        const f32 fit_y = render::vec3_length(down) * (hi[1] - lo[1]) / 2.f / tan_half_y;
        const f32 back = std::max(0.2f, 1.25f * std::max(fit_x, fit_y));
        const Vec3 ink_corners[4]{
            render::vec3_add(c0, render::vec3_add(render::vec3_scale(across, lo[0]), render::vec3_scale(down, lo[1]))),
            render::vec3_add(c0, render::vec3_add(render::vec3_scale(across, hi[0]), render::vec3_scale(down, lo[1]))),
            render::vec3_add(c0, render::vec3_add(render::vec3_scale(across, hi[0]), render::vec3_scale(down, hi[1]))),
            render::vec3_add(c0, render::vec3_add(render::vec3_scale(across, lo[0]), render::vec3_scale(down, hi[1])))};
        struct Framed {
            bool submitted{};   // this quad's own draw reached the command list
            u64  world_drawn{};
            u64  differ{};
            u64  footprint{};   // pixels inside the inked part's screen rectangle
            u64  meshed{};      // ... that an opaque mesh draw wrote
            u32  occluder{};    // the batch id that wrote most of them
        };
        const auto framed_draws = [&](f32 side, f32 distance, const std::string& suffix) {
            Framed r;
            render::FlyCamera cam;
            cam.eye = render::vec3_add(inked, render::vec3_scale(front, side * distance));
            cam.look_at(inked);
            for (u32 f = 0; f < 30 && raster.work_queued(); ++f) (void)renderer.capture(cam, 320, 180);
            bind.reset_stats();
            Result<render::CapturedFrame> on = renderer.capture(cam, 960, 540, render::CaptureOptions{true, true});
            r.world_drawn = bind.stats().world_drawn;
            for (const render::CanvasWorldQuad& placed : bind.world_quads()) r.submitted |= placed.draw == wq.draw && placed.drawn;
            (void)renderer.set_canvases(without);
            Result<render::CapturedFrame> off = renderer.capture(cam, 960, 540, render::CaptureOptions{true, true});
            (void)renderer.set_canvases(set);
            renderer.set_canvas_shown_receivers(bind.shown_placements());
            if (!on.ok() || !off.ok()) return r;
            const render::CapturedFrame& frame = on.value();
            r.differ = bytes_differing(frame, off.value());

            const render::Mat4 clip_from_world = cam.view_proj(960.f / 540.f);
            f32 x0 = 960.f, y0 = 540.f, x1 = 0.f, y1 = 0.f;
            for (const Vec3& p : ink_corners) {
                const Vec4 clip = render::mat4_transform(clip_from_world, Vec4{p.x, p.y, p.z, 1.f});
                const f32 x = (clip.x / clip.w * 0.5f + 0.5f) * 960.f, y = (0.5f - clip.y / clip.w * 0.5f) * 540.f;
                x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
            }
            std::map<u32, u64> writers;
            const u32 px0 = static_cast<u32>(std::clamp(x0, 0.f, 960.f)), px1 = static_cast<u32>(std::clamp(x1, 0.f, 960.f));
            const u32 py0 = static_cast<u32>(std::clamp(y0, 0.f, 540.f)), py1 = static_cast<u32>(std::clamp(y1, 0.f, 540.f));
            for (u32 y = py0; y < py1; ++y)
                for (u32 x = px0; x < px1; ++x) {
                    const u32 id = frame.draw_ids[static_cast<std::size_t>(y) * frame.width + x];
                    ++r.footprint;
                    if (id != 0) ++r.meshed, ++writers[id];
                }
            for (const auto& [id, n] : writers)
                if (r.occluder == 0 || n > writers[r.occluder]) r.occluder = id;
            std::printf("      world quad %s framed from %.2f %.2f %.2f (%.2f m): %llu world draws, own draw %s, %llu bytes differ from the frame "
                        "without it, %llu of %llu footprint px written by meshes (most by batch %u)\n",
                        hex(canvas).c_str(), cam.eye.x, cam.eye.y, cam.eye.z, distance, static_cast<unsigned long long>(r.world_drawn),
                        r.submitted ? "submitted" : "NOT submitted", static_cast<unsigned long long>(r.differ),
                        static_cast<unsigned long long>(r.meshed), static_cast<unsigned long long>(r.footprint), r.occluder);
            if (!out_dir.empty()) {
                const std::string stem = "world_" + level + "_" + hex(canvas) + suffix;
                (void)ui::write_png_file(out_dir / (stem + ".png"), frame);
                (void)ui::write_png_file(out_dir / (stem + "_off.png"), off.value());
            }
            return r;
        };
        const Framed seen = framed_draws(1.f, back, "");
        if (seen.submitted && seen.world_drawn > 0 && seen.differ > 2000) {
            ++drawn_panels;
            continue;
        }
        // The game depth-tests these too: prim bucket 1 (mode 3) is drawn with a depth
        // test LESS_EQUAL without write. So a panel buried in nearer geometry is hidden in
        // the game as well; it is excluded only when its own draw was submitted and, from 0.2 m on either side,
        // meshes write its whole inked footprint while it changes no byte.
        const Framed ahead = framed_draws(1.f, 0.2f, "_front"), behind = framed_draws(-1.f, 0.2f, "_back");
        const auto covered = [](const Framed& f) {
            return f.submitted && f.world_drawn > 0 && f.differ == 0 && f.footprint > 0 && f.meshed == f.footprint;
        };
        if (covered(ahead) && covered(behind)) {
            covered_panels.push_back(canvas);
            std::printf("      world quad %s EXCLUDED as covered: submitted, 0 bytes changed and meshes on its whole footprint from 0.2 m in "
                        "front (batch %u) and behind (batch %u)\n", hex(canvas).c_str(), ahead.occluder, behind.occluder);
            continue;
        }
        // A panel behind a receiver's transparent texels shows through them, as it does in the game.
        const auto shows = [](const Framed& f) { return f.submitted && f.world_drawn > 0 && f.differ > 2000; };
        if (shows(ahead) || shows(behind)) {
            ++drawn_panels;
            std::printf("      world quad %s draws seen from 0.2 m %s\n", hex(canvas).c_str(), shows(ahead) ? "in front" : "behind");
        }
    }
    renderer.set_view_layers(render::kViewMarkers | render::kViewMarkerCubes);
    check(drawn_panels > 0 && drawn_panels + covered_panels.size() == framed.size(),
          "a Free World canvas draws in the world (" + std::to_string(drawn_panels) + " of " + std::to_string(framed.size()) + " panels, "
              + std::to_string(covered_panels.size()) + " excluded as covered by nearer geometry)");

    const u64 rendered = raster.stats().canvases_rendered;
    for (u32 f = 0; f < 10; ++f) (void)renderer.capture(start, 320, 180);
    check(raster.stats().canvases_rendered == rendered, "world canvases do not render their RTs again while nothing is edited (" +
                                                            std::to_string(raster.stats().canvases_rendered - rendered) + " renders in 10 frames)");
}

void run(Corpus& corpus, const std::string& level, const fs::path& out_dir) {
    auto created = render::PreviewRenderer::create(render::PreviewOptions{});
    if (!check(created.ok(), "renderer created")) return;
    render::PreviewRenderer& renderer = *created.value();
    render::CanvasRaster*    raster = render::canvas_raster_of(renderer);
    render::CanvasBind*      bind = render::canvas_bind_of(renderer);
    if (!check(raster != nullptr && bind != nullptr, "the preview made and registered its canvas raster and bind")) return;
    raster->set_sources(corpus.sources());

    ui::EditorSession session;
    session.load_names(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt");
    session.add_level_roster(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json");
    std::unique_ptr<ui::ViewportAssets> assets;
    bool opened = session.open_stock_level(test::corpus_dir(), level).ok();
    if (opened) {
        assets = std::make_unique<ui::ViewportAssets>(session.corpus(), session.settings().level_name,
                                                      [&session](std::vector<u8>& out) { return importers::document_static_instances(session.document(), out); },
                                                      &session.document());
        opened = load_level(renderer, session, session.document(), *assets);
    }
    if (!check(opened, level + " opens and loads")) return;

    const ui::CanvasRowSet rows = ui::canvas_rows(session.document());
    const render::SceneData&     scene = renderer.scene();
    const render::MeshScene&     mesh = renderer.live_scene().mesh();
    const render::MaterialScene& materials = renderer.material_scene();

    auto set = std::make_shared<render::CanvasSet>();
    std::map<u64, u32> index_of;
    std::map<u32, u32> draw_of_row;
    for (u32 r = 0; r < rows.rows.size(); ++r) {
        const ui::CanvasRow& row = rows.rows[r];
        if (row.canvas == 0) continue;
        auto [it, inserted] = index_of.try_emplace(row.canvas, static_cast<u32>(set->canvases.size()));
        if (inserted) {
            std::shared_ptr<const CanvasQuads> q = corpus.layout(row.canvas);
            set->canvases.push_back(q);
            set->reasons.push_back(q ? render::PlateReason::Count : render::PlateReason::MissingAsset);
        }
        render::CanvasDraw d;
        d.canvas = it->second;
        d.mode = row.mode == ui::CanvasMode::Override ? render::CanvasDrawMode::Override : render::CanvasDrawMode::Free;
        d.placement = row.placement == ui::CanvasPlacement::World ? render::CanvasDrawPlacement::World
                    : row.placement == ui::CanvasPlacement::Docked ? render::CanvasDrawPlacement::Docked : render::CanvasDrawPlacement::Unplaced;
        if (d.mode == render::CanvasDrawMode::Override)
            d.placements = g_mutant == "component-placements" ? row.placements : scene_placements(scene, row.receiver.value_or(row.actor));
        d.texture = row.texture;
        d.world = render::mat4_from_affine(row.world);
        d.pixels = row.pixels;
        d.scale_min = row.scale_min;
        d.scale_max = row.scale_max;
        draw_of_row.emplace(r, static_cast<u32>(set->draws.size()));
        set->draws.push_back(d);
    }
    // CSharedCanvasUICR actors show their source row's canvas on their own model (canvas_wiring.cpp).
    const std::size_t own_row_draws = set->draws.size();   // the board is found through its own CCanvasUICR row
    u32 shared_draws = 0;
    u32 shared_placed = 0;
    u32 shared_own_texture = 0;
    for (const ui::SharedCanvasRow& shared : rows.shared) {
        const auto source = shared.source_row ? draw_of_row.find(*shared.source_row) : draw_of_row.end();
        if (source == draw_of_row.end() || set->draws[source->second].mode != render::CanvasDrawMode::Override) continue;
        render::CanvasDraw d = set->draws[source->second];
        d.placements = g_mutant == "no-shared" ? std::vector<u32>{} : scene_placements(scene, shared.actor);
        if (shared.texture != 0) {
            d.texture = shared.texture;
            ++shared_own_texture;
        }
        shared_placed += !d.placements.empty();
        set->draws.push_back(std::move(d));
        ++shared_draws;
    }
    check(shared_draws == 0 || shared_placed > 0,
          "CSharedCanvasUICR rows reach their actors' placements (" + std::to_string(shared_placed) + " of " + std::to_string(shared_draws) + ")");
    std::printf("      %zu shared canvas rows, %u drawn through their source's Override row, %u on their own texture\n", rows.shared.size(), shared_draws,
                shared_own_texture);

    // A constructed receiver on one placement of a multi-instance batch: that batch then mixes a canvas with
    // none, so the first-instance must-fail has a batch to bite on however the level's own rows split.
    const auto first_canvas = std::find_if(set->canvases.begin(), set->canvases.end(), [](const auto& q) { return q != nullptr; });
    std::set<u64> row_textures;
    for (const render::CanvasDraw& d : set->draws) row_textures.insert(d.texture);
    for (u32 b = 0; b < mesh.batches.size() && first_canvas != set->canvases.end(); ++b) {
        const render::MeshBatch& batch = mesh.batches[b];
        const u64                base = slots_of(materials, b).base;
        if (batch.instance_count < 2 || batch.canvas_receiver || base == 0 || row_textures.contains(base)) continue;
        render::CanvasDraw d;
        d.canvas = static_cast<u32>(first_canvas - set->canvases.begin());
        d.mode = render::CanvasDrawMode::Override;
        d.placement = render::CanvasDrawPlacement::World;
        d.placements = {mesh.instances[batch.first_instance].pad};
        d.texture = base;
        d.world = render::mat4_identity();
        set->draws.push_back(d);
        std::printf("      constructed mixed receiver: batch %u (%u instances), placement %u, texture %s\n", b, batch.instance_count, d.placements.front(),
                    hex(base).c_str());
        break;
    }
    // A constructed receiver whose texture only a pass map holds, preferring a layered emissive map. No stock row of
    // this level has one the preview samples: batches 148 and 115 hold theirs in layer3/layer2_emissive_map, which
    // their lit (non-layered) law never reads, in the game as here.
    for (const u32 first_slot : {2u + render::kPassMapLayer1Emissive, 2u}) {
        bool made = false;
        for (u32 b = 0; b < mesh.batches.size() && first_canvas != set->canvases.end() && !made; ++b) {
            const render::MeshBatch& batch = mesh.batches[b];
            if (batch.instance_count == 0 || batch.canvas_receiver) continue;
            const render::MaterialScene::CanvasSlots slots = materials.canvas_slots(b);
            const u32 last_slot = first_slot == 2u ? static_cast<u32>(slots.size()) : 2u + render::kPassMapLayer3Emissive + 1u;
            const BatchSlots own = slots_of(materials, b);
            for (u32 k = first_slot; k < last_slot && !made; ++k) {
                if (slots[k] >= materials.textures.size()) continue;
                const u64 texture = materials.textures[slots[k]].asset;
                if (texture == 0 || texture == own.base || texture == own.emissive || row_textures.contains(texture)) continue;
                render::CanvasDraw d;
                d.canvas = static_cast<u32>(first_canvas - set->canvases.begin());
                d.mode = render::CanvasDrawMode::Override;
                d.placement = render::CanvasDrawPlacement::World;
                d.placements = {mesh.instances[batch.first_instance].pad};
                d.texture = texture;
                d.world = render::mat4_identity();
                set->draws.push_back(d);
                row_textures.insert(texture);
                std::printf("      constructed pass-map receiver: batch %u, placement %u, pass map %u, texture %s\n", b, d.placements.front(), k - 2u,
                            hex(texture).c_str());
                made = true;
            }
        }
        if (made) break;
    }

    // Census: where each Override row's texture is bound on its receiver's batches, and whether a batch
    // mixes receivers (the first-instance remap would then be wrong for the rest).
    std::map<u32, std::vector<std::pair<u32, u32>>> batches_of_placement;   // placement -> (batch, instance)
    for (u32 b = 0; b < mesh.batches.size(); ++b)
        for (u32 k = 0; k < mesh.batches[b].instance_count; ++k) {
            const u32 inst = mesh.batches[b].first_instance + k;
            if (inst < mesh.instances.size()) batches_of_placement[mesh.instances[inst].pad].emplace_back(b, inst);
        }
    std::map<std::pair<u32, u64>, u32> receiver_canvas;   // (placement, texture) -> canvas, last row wins
    for (const render::CanvasDraw& d : set->draws)
        if (d.mode == render::CanvasDrawMode::Override && d.texture != 0)
            for (u32 p : d.placements) receiver_canvas[{p, d.texture}] = d.canvas;
    u32 rows_override = 0, rows_base = 0, rows_emissive = 0, rows_pass_map = 0, rows_unbound = 0, rows_no_canvas = 0, mixed = 0;
    std::optional<std::pair<u32, u32>> pass_map_view;   // a receiver whose canvas texture only a pass map holds
    u32                                pass_map_canvas = 0;
    u64                                pass_map_texture = 0;
    std::set<u64> unbound_textures;
    std::set<u32> mixed_batches;
    std::optional<std::pair<u32, u32>> board, mixed_view;   // (batch, instance)
    std::map<u32, std::pair<u32, u32>> receiver_view;       // canvas -> an unmixed receiver batch's (batch, instance)
    for (const render::CanvasDraw& d : set->draws) {
        if (d.mode != render::CanvasDrawMode::Override) continue;
        const bool own_row = static_cast<std::size_t>(&d - set->draws.data()) < own_row_draws;
        ++rows_override;
        if (!set->canvases[d.canvas]) {
            ++rows_no_canvas;
            continue;
        }
        if (d.texture == kScoreboardTexture) {
            std::string where;
            for (u32 p : d.placements) where += ' ' + std::to_string(p) + "(" + std::to_string(batches_of_placement.contains(p) ? batches_of_placement.at(p).size() : 0) + ")";
            std::printf("      scoreboard row: canvas %s, placements (batch instances):%s\n", hex(set->canvases[d.canvas]->canvas).c_str(), where.c_str());
        }
        bool base = false, emissive = false, pass_map = false;
        for (u32 p : d.placements) {
            const auto bp = batches_of_placement.find(p);
            if (bp == batches_of_placement.end()) continue;
            for (const auto& [b, inst] : bp->second) {
                const BatchSlots s = slots_of(materials, b);
                const bool in_pass_map = pass_map_holds(materials, b, d.texture);
                if (s.base != d.texture && s.emissive != d.texture && !in_pass_map) continue;
                pass_map = pass_map || in_pass_map;
                if (in_pass_map && s.base != d.texture && s.emissive != d.texture && !pass_map_view) {
                    pass_map_view = std::pair{b, inst};
                    pass_map_canvas = d.canvas;
                    pass_map_texture = d.texture;
                }
                base = base || s.base == d.texture;
                emissive = emissive || s.emissive == d.texture;
                if (d.texture == kScoreboardTexture && own_row && !board && (mesh.instances[inst].flags & render::kCanvasReceiverRow) != 0) board = std::pair{b, inst};
                const render::MeshBatch& batch = mesh.batches[b];
                for (u32 k = 0; k < batch.instance_count; ++k) {
                    const auto other = receiver_canvas.find({mesh.instances[batch.first_instance + k].pad, d.texture});
                    if (other == receiver_canvas.end() || other->second != receiver_canvas.at({p, d.texture})) {
                        if (mixed_batches.insert(b).second) {
                            ++mixed;
                            std::printf("      batch %u mixes receivers: texture %s, %u instances, placement %u wants canvas %u, placement %u %s\n", b,
                                        hex(d.texture).c_str(), batch.instance_count, p, receiver_canvas.at({p, d.texture}),
                                        mesh.instances[batch.first_instance + k].pad,
                                        other == receiver_canvas.end() ? "wants none" : ("wants canvas " + std::to_string(other->second)).c_str());
                            if (!mixed_view) mixed_view = std::pair{b, inst};
                            for (const u32 shown_p : {p, mesh.instances[batch.first_instance + k].pad}) {
                                const model::Actor& oa = session.document().actors[scene.placement_actor[shown_p]];
                                std::string types;
                                for (const model::ComponentInstance& c : oa.components)
                                    for (const codecs::CrEmitter& e : codecs::cr_emitters())
                                        if (e.system == c.system) { types += ' '; types += e.type_name; }
                                std::printf("        placement %u flags %x actor %s:%s\n", shown_p, scene.instances[shown_p].flags, oa.name.c_str(), types.c_str());
                            }
                        }
                        break;
                    }
                }
                if (batch.canvas_receiver) receiver_view.try_emplace(d.canvas, b, inst);
            }
        }
        rows_base += base;
        rows_emissive += emissive && !base;
        rows_pass_map += pass_map && !base && !emissive;
        if (!base && !emissive && !pass_map) {
            ++rows_unbound;
            if (!unbound_textures.contains(d.texture))
                for (u32 p : d.placements) {
                    const render::GpuInstance& g = scene.instances[p];
                    const u32 kind = g.klass < scene.classes.size() ? static_cast<u32>(scene.classes[g.klass].kind) : 99u;
                    const u64 key = g.klass < scene.classes.size() ? scene.classes[g.klass].key : 0;
                    std::printf("      texture %s: placement %u, class kind %u key %s, flags %x, %zu batch instances\n", hex(d.texture).c_str(), p, kind,
                                hex(key).c_str(), g.flags, batches_of_placement.contains(p) ? batches_of_placement.at(p).size() : std::size_t{0});
                    const model::Actor& a = session.document().actors[scene.placement_actor[p]];
                    std::string types;
                    for (const model::ComponentInstance& c : a.components)
                        for (const codecs::CrEmitter& e : codecs::cr_emitters())
                            if (e.system == c.system) { types += ' '; types += e.type_name; }
                    std::printf("        actor %s:%s\n", a.name.c_str(), types.c_str());
                }
            const auto drawn = std::find_if(d.placements.begin(), d.placements.end(), [&](u32 p) { return batches_of_placement.contains(p); });
            if (unbound_textures.insert(d.texture).second && drawn != d.placements.end())
                if (const auto bp = batches_of_placement.find(*drawn); bp != batches_of_placement.end())
                    for (const auto& [b, inst] : bp->second) {
                        const BatchSlots s = slots_of(materials, b);
                        const u32 law = b < materials.batch_law.size() ? materials.batch_law[b].flags : 0u;
                        std::printf("      texture %s, placement %u, batch %u: material %s, law flags %x, base %s, emissive %s, mode %u\n", hex(d.texture).c_str(),
                                    *drawn, b, hex(mesh.batches[b].material).c_str(), law, hex(s.base).c_str(), hex(s.emissive).c_str(),
                                    b < materials.batch_mode.size() ? static_cast<u32>(materials.batch_mode[b]) : 99u);
                        print_texture_slots(assets->material_sources(), materials, mesh.batches[b], b, d.texture);
                    }
        }
    }
    std::printf("      %s: %u Override rows: %u base colour, %u emissive, %u another pass map only, %u bound in no slot the preview draws, %u without a canvas; %u batches mix receivers\n",
                level.c_str(), rows_override, rows_base, rows_emissive, rows_pass_map, rows_unbound, rows_no_canvas, mixed);
    for (u64 t : unbound_textures) std::printf("      bound in no drawn slot: texture %s\n", hex(t).c_str());
    check(rows_base + rows_emissive > 0, "Override rows find their texture in a slot their receiver's batches draw");

    check(renderer.set_canvases(set).ok(), "set_canvases accepts the level's set");
    renderer.set_canvas_shown_receivers(bind->shown_placements());
    std::printf("      %zu receiver placements show a canvas on their mesh\n", bind->shown_placements().size());
    check(bind->receivers() > 0, "the bind holds the receivers' (placement, texture) keys (" + std::to_string(bind->receivers()) + ")");
    world_checks(renderer, *bind, *raster, set, level, out_dir);
    if (!check(board.has_value(), "the scoreboard's texture is bound on its receiver's batches")) return;
    check(!mixed_batches.contains(board->first), "the scoreboard's batch draws one canvas on all its placements (shared rows included)");
    std::vector<std::pair<u32, u32>> board_parts{*board};
    for (const auto& [canvas, view] : receiver_view) {
        const u64 c = set->canvases[canvas]->canvas;
        if (c == kTimerCanvas || std::find(std::begin(kScorePanelCanvases), std::end(kScorePanelCanvases), c) != std::end(kScorePanelCanvases))
            board_parts.push_back(view);
    }
    const Vec3 arena_middle{0.f, 0.f, 0.f};
    const std::optional<render::FlyCamera> cam = camera_framing(mesh, board_parts, *board, arena_middle);
    if (!check(cam.has_value(), "a camera frames the scoreboard with its timer and score panels")) return;
    std::printf("      wide scoreboard view: %zu parts, eye %.1f %.1f %.1f\n", board_parts.size(), cam->eye.x, cam->eye.y, cam->eye.z);

    const auto settle = [&](const render::FlyCamera& view) {
        for (u32 f = 0; f < 120; ++f) {
            bind->reset_stats();
            (void)renderer.capture(view, 320, 180);
            if (bind->stats().matched > 0 && bind->stats().unready == 0) return;
        }
    };
    // Where each canvas lands: the UV rect of every receiver batch that draws it.
    {
        std::map<u32, std::set<u32>> batches_of_canvas;
        for (const render::CanvasDraw& d : set->draws) {
            if (d.mode != render::CanvasDrawMode::Override) continue;
            for (const u32 p : d.placements)
                if (const auto bp = batches_of_placement.find(p); bp != batches_of_placement.end())
                    for (const auto& [b, inst] : bp->second) {
                        const BatchSlots s = slots_of(materials, b);
                        if (s.base == d.texture || s.emissive == d.texture) batches_of_canvas[d.canvas].insert(b);
                    }
        }
        for (const auto& [canvas, batches] : batches_of_canvas) {
            if (!set->canvases[canvas]) continue;
            std::string rects;
            for (const u32 b : batches) {
                const render::MeshBatch& rb = mesh.batches[b];
                f32 lo[2]{1e30f, 1e30f}, hi[2]{-1e30f, -1e30f};
                for (u32 k = 0; k < rb.index_count; ++k) {
                    const std::size_t v = static_cast<std::size_t>(i64{rb.base_vertex} + mesh.indices[rb.first_index + k]);
                    if (v >= mesh.vertices.size()) continue;
                    for (int c = 0; c < 2; ++c) lo[c] = std::min(lo[c], mesh.vertices[v].uv[c]), hi[c] = std::max(hi[c], mesh.vertices[v].uv[c]);
                }
                const render::BatchPass& bp = materials.batch_pass[b];
                char buf[192];
                std::snprintf(buf, sizeof buf, " batch %u uv%u [%.3f..%.3f x %.3f..%.3f] material %s type %u blend %u", b, rb.uv_set, lo[0], hi[0], lo[1], hi[1],
                              hex(rb.material).c_str(), bp.material_type, bp.blend_mode);
                rects += buf;
            }
            std::printf("      canvas %s (%ux%u) lands on:%s\n", hex(set->canvases[canvas]->canvas).c_str(), set->canvases[canvas]->width,
                        set->canvases[canvas]->height, rects.c_str());
        }
    }
    // One receiver per canvas, close up. With Game UI each must draw its canvas: the frame differs
    // from the same view with that canvas's rows refused, where the receiver draws its own texture.
    const auto close_ups = [&](bool compare) {
        for (const auto& [canvas, view] : receiver_view) {
            // A receiver whose emissive fades near the eye is dark up close, in the game as here: view it from past the fade.
            const codecs::MaterialLawParams law = view.first < materials.batch_law.size() ? materials.batch_law[view.first] : codecs::MaterialLawParams{};
            const f32 past_fade = (law.flags & codecs::kLawFadeNear) != 0u ? std::max(law.near_start, law.near_end) + 1.f : 0.5f;
            const std::optional<render::FlyCamera> close = camera_facing(mesh, view.first, view.second, past_fade, 1.6f, true);
            if (!close) continue;
            const std::string name = "bind_" + level + "_" + hex(set->canvases[canvas]->canvas);
            if (compare) settle(*close);
            else for (u32 f = 0; f < 10; ++f) (void)renderer.capture(*close, 320, 180);
            Result<render::CapturedFrame> frame = renderer.capture(*close, 960, 540, render::CaptureOptions{true, true});
            u64 covered = 0;
            if (frame.ok()) {
                const render::CapturedFrame& f = frame.value();
                for (std::size_t px = 0; px < f.draw_ids.size(); ++px)
                    covered += f.draw_ids[px] == view.first + 1 || (px < f.translucent_draw_ids.size() && f.translucent_draw_ids[px] == view.first + 1);
            }
            std::printf("      canvas %s: receiver batch %u covers %llu pixels of its close-up from %.1f m (law flags %x, near fade %.1f..%.1f m)\n",
                        hex(set->canvases[canvas]->canvas).c_str(), view.first, static_cast<unsigned long long>(covered), past_fade, law.flags,
                        law.near_start, law.near_end);
            {
                const render::MeshBatch& rb = mesh.batches[view.first];
                f32 lo[2]{1e30f, 1e30f}, hi[2]{-1e30f, -1e30f};
                for (u32 k = 0; k < rb.index_count; ++k) {
                    const std::size_t v = std::size_t(i64{rb.base_vertex} + mesh.indices[rb.first_index + k]);
                    if (v >= mesh.vertices.size()) continue;
                    for (int c = 0; c < 2; ++c) lo[c] = std::min(lo[c], mesh.vertices[v].uv[c]), hi[c] = std::max(hi[c], mesh.vertices[v].uv[c]);
                }
                const render::BatchPass& bp = materials.batch_pass[view.first];
                std::printf("        uv set %u: u %.3f..%.3f v %.3f..%.3f; emissive uvtransform %.3f %.3f %.3f %.3f; canvas %ux%u\n", rb.uv_set, lo[0], hi[0], lo[1], hi[1],
                            bp.layer0_emissive.uv[0], bp.layer0_emissive.uv[1], bp.layer0_emissive.uv[2], bp.layer0_emissive.uv[3],
                            set->canvases[canvas]->width, set->canvases[canvas]->height);
            }
            const bool is_board = view.first == board->first;
            if (compare && is_board) check(covered > 0, "the close-up of the scoreboard's canvas " + hex(set->canvases[canvas]->canvas) + " shows its receiver");
            if (compare)
                if (ID3D12Resource* rt_resource = raster->resource(canvas)) {
                    const D3D12_RESOURCE_DESC desc = rt_resource->GetDesc();
                    const u64 w = set->canvases[canvas]->width, h = set->canvases[canvas]->height;
                    const u64 skew = desc.Width * h > desc.Height * w ? desc.Width * h - desc.Height * w : desc.Height * w - desc.Width * h;
                    check(skew <= std::max(w, h), "canvas " + hex(set->canvases[canvas]->canvas) + "'s RT is " + std::to_string(desc.Width) + "x"
                                                      + std::to_string(desc.Height) + ", the canvas's own " + std::to_string(w) + "x" + std::to_string(h)
                                                      + " shape, as the game's pool sizes it");
                }
            const std::optional<render::CapturedFrame> rt = compare ? read_canvas_rt(raster->resource(canvas)) : std::nullopt;
            bool ink = false;
            for (std::size_t px = 3; rt && px < rt->rgba.size() && !ink; px += 4) ink = rt->rgba[px] != 0;
            if (rt && !out_dir.empty()) (void)ui::write_png_file(out_dir / (name + "_rt.png"), *rt);
            if (frame.ok() && !out_dir.empty())
                (void)ui::write_png_file(out_dir / (name + (compare ? ".png" : "_no_game_ui_env.png")), frame.value());
            if (!compare || !frame.ok()) continue;
            // An empty RT or a receiver out of view cannot tell the canvas from the receiver's own texture.
            if (covered == 0 || !ink) {
                std::printf("      canvas %s not compared: %s\n", hex(set->canvases[canvas]->canvas).c_str(), covered == 0 ? "receiver not in view" : "RT has no ink");
                check(!is_board, "the scoreboard's canvas is compared against its receiver's own texture");
                continue;
            }
            auto refused = std::make_shared<render::CanvasSet>(*set);
            for (render::CanvasDraw& d : refused->draws)
                if (d.canvas == canvas) d.texture = 0;
            (void)renderer.set_canvases(refused);
            for (u32 f = 0; f < 10; ++f) (void)renderer.capture(*close, 320, 180);
            Result<render::CapturedFrame> own = renderer.capture(*close, 960, 540);
            (void)renderer.set_canvases(set);
            renderer.set_canvas_shown_receivers(bind->shown_placements());
            const u64 differ = own.ok() ? bytes_differing(frame.value(), own.value()) : 0;
            // Only the board is known to carry content its own texture lacks; another canvas need only change the frame.
            check(differ > (is_board ? frame.value().rgba.size() / 100 : 0), "the receiver of canvas " + hex(set->canvases[canvas]->canvas) + " (batch "
                                                               + std::to_string(view.first) + ") draws the canvas, not its own texture ("
                                                               + std::to_string(differ) + " bytes differ)");
            if (own.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / (name + "_own_texture.png"), own.value());
        }
    };
    settle(*cam);
    bind->reset_stats();
    Result<render::CapturedFrame> on = renderer.capture(*cam, 960, 540);
    const render::CanvasBindStats on_stats = bind->stats();
    if (g_no_game_ui_env) {
        check(on.ok() && on_stats.matched == 0 && on_stats.split == 0, "with ECHO_NO_GAME_UI=1 no canvas is bound (" + std::to_string(on_stats.matched) + " binds)");
        if (on.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_no_game_ui_env.png"), on.value());
        close_ups(false);
        return;
    }
    std::printf("      frame with Game UI: %llu receiver binds, %llu drew the canvas, %llu not ready\n", static_cast<unsigned long long>(on_stats.matched),
                static_cast<unsigned long long>(on_stats.remapped), static_cast<unsigned long long>(on_stats.unready));
    check(on.ok() && on_stats.remapped > 0, "the scoreboard's RT draws on its receiver's mesh");
    check(on_stats.matched == on_stats.remapped, "every receiver bind in the frame draws its canvas or plate, never the placeholder");

    std::printf("      %zu canvases have a receiver to view close up\n", receiver_view.size());
    std::set<u32> unviewed;
    for (const render::CanvasDraw& d : set->draws)
        if (d.mode == render::CanvasDrawMode::Override && set->canvases[d.canvas] && !receiver_view.contains(d.canvas)) unviewed.insert(d.canvas);
    std::string unviewed_list;
    for (u32 c : unviewed) unviewed_list += ' ' + hex(set->canvases[c]->canvas);
    std::printf("      Override canvases with no receiver batch:%s\n", unviewed_list.c_str());
    for (const u64 panel : kScorePanelCanvases) {
        const bool viewed = std::any_of(receiver_view.begin(), receiver_view.end(), [&](const auto& e) { return set->canvases[e.first]->canvas == panel; });
        check(viewed, "the score panel canvas " + hex(panel) + " has a receiver batch drawn with it");
    }
    for (const ui::CanvasRow& row : rows.rows)
        if (row.canvas == kTeamBoardCanvas) {
            const std::vector<u32> own = scene_placements(scene, row.actor);
            const std::vector<u32> receiving = row.receiver ? scene_placements(scene, *row.receiver) : std::vector<u32>{};
            std::printf("      team board row: mode %u, placement %u, actor placement %d, receiver placement %d, texture %s, %zu component placements\n",
                        static_cast<u32>(row.mode), static_cast<u32>(row.placement), own.empty() ? -1 : static_cast<int>(own.front()),
                        receiving.empty() ? -1 : static_cast<int>(receiving.front()), hex(row.texture).c_str(), row.placements.size());
        }
    // The canvases' empty texels leave the scene behind visible, as the game draws the scoreboard: no black
    // quad around a board. Judged on the unlit receivers that blend or alpha-test (type 10) on the canvas's
    // alpha, over each receiver's whole footprint (drawn with its law reading as base-coloured, so nothing
    // clips). A footprint pixel is wrong where it is near black over a lit scene behind (the same view with
    // those receivers at opacity 0), or where nothing drew although the scene without the receivers (Game UI off,
    // unscripted meshes off) has a draw there: a hole whose depth a pass that did not clip still wrote.
    // An opaque receiver is opaque in the game too.
    {
        std::set<u32> see_through;
        for (const render::CanvasDraw& d : set->draws) {
            if (d.mode != render::CanvasDrawMode::Override || d.texture == 0) continue;
            for (const u32 p : d.placements)
                if (const auto bp = batches_of_placement.find(p); bp != batches_of_placement.end())
                    for (const auto& [b, inst] : bp->second) {
                        const codecs::MaterialLawParams& law = materials.batch_law[b];
                        const u16 type = materials.batch_pass[b].material_type;
                        const bool unlit = (law.flags & (codecs::kLawHasBaseColour | codecs::kLawHasEmissive)) == codecs::kLawHasEmissive;
                        if (slots_of(materials, b).emissive == d.texture && unlit && (type == 10 || codecs::material_type_is_transparent(type)))
                            see_through.insert(b);
                    }
        }
        // `materials` is the renderer's own scene: set_batch_law writes the very rows it reads.
        std::map<u32, codecs::MaterialLawParams> own_law;
        for (const u32 b : see_through) own_law[b] = materials.batch_law[b];
        const auto capture_with_laws = [&](const auto& law_of) {
            for (const auto& [b, law] : own_law) (void)renderer.set_batch_law(b, law_of(law));
            settle(*cam);
            for (u32 f = 0; f < 10; ++f) (void)renderer.capture(*cam, 320, 180);
            return renderer.capture(*cam, 960, 540, render::CaptureOptions{true, true});
        };
        Result<render::CapturedFrame> shown = capture_with_laws([](codecs::MaterialLawParams law) { return law; });
        Result<render::CapturedFrame> footprint = capture_with_laws([](codecs::MaterialLawParams law) {
            law.flags |= codecs::kLawHasBaseColour;
            return law;
        });
        Result<render::CapturedFrame> behind = capture_with_laws([](codecs::MaterialLawParams law) {
            law.opacity_scale = 0.f;
            return law;
        });
        for (const auto& [b, law] : own_law) (void)renderer.set_batch_law(b, law);
        // Without markers: Game UI off draws the receivers' own marker cubes, which the shown frame hides.
        renderer.set_game_ui(false);
        renderer.set_unscripted_instance_models(false);
        renderer.set_view_layers(0);
        for (u32 f = 0; f < 10; ++f) (void)renderer.capture(*cam, 320, 180);
        Result<render::CapturedFrame> ui_off = renderer.capture(*cam, 960, 540, render::CaptureOptions{true, true});
        renderer.set_view_layers(render::kViewMarkers | render::kViewMarkerCubes);
        renderer.set_unscripted_instance_models(render::kPreviewUnscriptedInstanceModelsByDefault);
        renderer.set_game_ui(true);
        settle(*cam);
        std::map<u32, std::array<u64, 3>> per_batch;   // batch -> (footprint pixels, black over a lit scene, holes)
        u64 covered = 0, black = 0, holes = 0;
        std::map<u32, u64> hole_under;   // the Game UI off frame's draw at each hole
        if (shown.ok() && footprint.ok() && behind.ok() && ui_off.ok()) {
            const render::CapturedFrame& f = shown.value();
            const render::CapturedFrame& fp = footprint.value();
            const render::CapturedFrame& g = behind.value();
            const render::CapturedFrame& u = ui_off.value();
            const auto id_at = [](const render::CapturedFrame& frame, std::size_t px) {
                const u32 translucent = px < frame.translucent_draw_ids.size() ? frame.translucent_draw_ids[px] : 0u;
                return translucent != 0 ? translucent : px < frame.draw_ids.size() ? frame.draw_ids[px] : 0u;
            };
            for (std::size_t px = 0; px < fp.draw_ids.size() && px * 4 + 2 < f.rgba.size() && px * 4 + 2 < g.rgba.size(); ++px) {
                const u32 owner = id_at(fp, px);
                if (owner == 0 || !see_through.contains(owner - 1)) continue;
                const u8* a = &f.rgba[px * 4];
                const u8* c = &g.rgba[px * 4];
                const bool is_black = std::max({a[0], a[1], a[2]}) * 3 + 12 <= std::max({c[0], c[1], c[2]});
                const u32  under = id_at(u, px);
                const bool is_hole = id_at(f, px) == 0 && under != 0 && !see_through.contains(under - 1);
                ++covered;
                black += is_black;
                holes += is_hole;
                std::array<u64, 3>& n = per_batch[owner - 1];
                ++n[0];
                n[1] += is_black;
                n[2] += is_hole;
                if (is_hole) ++hole_under[under];
            }
            if (!out_dir.empty()) {
                (void)ui::write_png_file(out_dir / ("bind_" + level + "_scoreboard_shown.png"), f);
                (void)ui::write_png_file(out_dir / ("bind_" + level + "_scoreboard_behind.png"), g);
            }
        }
        for (const auto& [b, n] : per_batch)
            std::printf("      see-through receiver batch %u (type %u): %llu footprint pixels, %llu near black over a lit scene, %llu holes over a draw\n", b,
                        materials.batch_pass[b].material_type, static_cast<unsigned long long>(n[0]), static_cast<unsigned long long>(n[1]),
                        static_cast<unsigned long long>(n[2]));
        for (const auto& [id, n] : hole_under) {
            const bool batch = id != ~0u && id - 1 < materials.batch_pass.size();
            std::printf("      holes over Game UI off draw %d: %llu (type %d blend %d%s)\n", batch ? static_cast<int>(id - 1) : -1,
                        static_cast<unsigned long long>(n), batch ? materials.batch_pass[id - 1].material_type : -1,
                        batch ? materials.batch_pass[id - 1].blend_mode : -1, batch && mesh.batches[id - 1].canvas_receiver ? ", a canvas receiver" : "");
        }
        check(covered > 0 && (black + holes) * 100 <= covered,
              "no black quad around the canvases in the scoreboard view: " + std::to_string(black) + " near black over a lit scene and " + std::to_string(holes)
                  + " holes of " + std::to_string(covered) + " see-through receiver footprint pixels");
    }
    // Buttons (scene.cpp): a CR15ButtonInteractCR actor's model is drawn at rest with its canvas
    // bound. A script on an ancestor owns a button with no script of its own: arena's arm-computer matchmaking button
    // (#209) is the one model of that kind, shown and placed by its parent's script when the menu opens. The game hides
    // it at rest (ruling #209b), so RestModels, and with it the bake and the export, leave it out. The viewport draws
    // it where the file leaves it, lists it as script-placed so the editor can mark it, and Hide folds it away.
    // The other arena buttons have no model row; they are scene-graph geometry at their real spots and must draw.
    {
        const auto system_named = [](std::string_view type_name) {
            for (const codecs::CrEmitter& e : codecs::cr_emitters())
                if (e.type_name == type_name) return e.system;
            return CsNameHash{};
        };
        const CsNameHash button_system = system_named("CR15ButtonInteractCRWin10");
        const CsNameHash script_system = system_named("CScriptCRWin10");
        check(static_cast<u64>(button_system) != 0 && static_cast<u64>(script_system) != 0, "the button and script systems are named");
        const std::vector<model::Actor>& actors = session.document().actors;
        const auto has_system = [](const model::Actor& a, CsNameHash system) {
            return std::any_of(a.components.begin(), a.components.end(), [&](const model::ComponentInstance& c) { return c.system == system; });
        };
        const auto scripted_ancestor = [&](u32 actor) -> std::optional<u32> {
            std::size_t hops = 0;
            for (u32 p = scene.actor_parent[actor]; p != render::SceneData::kNoActor && hops < actors.size(); p = scene.actor_parent[p], ++hops)
                if (has_system(actors[p], script_system)) return p;
            return std::nullopt;
        };
        u32 free_models = 0, free_drawn = 0, owned_models = 0, owned_out_of_bake = 0, owned_shown = 0;
        const codecs::RestModels rest_models(session.document());
        std::vector<ActorId>     owned_actors;
        std::vector<u32>         owned_placements;
        std::optional<std::pair<u32, u32>> button_view;
        std::set<u32> modelled_actors;
        for (u32 p = 0; p < scene.instances.size(); ++p) {
            const u32 actor = scene.placement_actor[p];
            if (!has_system(actors[actor], button_system)) continue;
            if (scene.instances[p].klass >= scene.classes.size() || scene.classes[scene.instances[p].klass].kind != render::ClassKind::DynamicMeshAsset) continue;
            modelled_actors.insert(actor);
            const auto bp = batches_of_placement.find(p);
            const bool has_batch = bp != batches_of_placement.end() && !bp->second.empty();
            if (const std::optional<u32> owner = scripted_ancestor(actor)) {
                ++owned_models;
                const bool listed = std::ranges::any_of(scene.script_placed_buttons, [&](const render::ScriptPlacedButton& b) { return b.actor == actor; });
                const bool in_game = scene.placement_component[p] < actors[actor].components.size()
                                     && rest_models.visible(actors[actor], actors[actor].components[scene.placement_component[p]]);
                const bool shown = (scene.instances[p].flags & render::kInstanceHiddenAtRest) == 0 && has_batch;
                owned_out_of_bake += listed && !in_game;
                owned_shown += shown;
                owned_actors.push_back(scene.actor_ids[actor]);
                owned_placements.push_back(p);
                std::printf("      button model on actor %u (nodeid %s) under scripted ancestor %u (nodeid %s): %s in the game at rest, %s, %s in the viewport\n",
                            actor, hex(scene.actor_nodeids[actor]).c_str(), *owner, hex(scene.actor_nodeids[*owner]).c_str(), in_game ? "VISIBLE" : "hidden",
                            listed ? "listed as script-placed" : "NOT LISTED", shown ? "shown" : "HIDDEN");
                continue;
            }
            ++free_models;
            if (has_batch) {
                ++free_drawn;
                if (!button_view) button_view = bp->second.front();
            }
        }
        std::printf("      button models: %u free (%u drawn), %u under a scripted ancestor (%u out of the bake, %u shown)\n", free_models, free_drawn,
                    owned_models, owned_out_of_bake, owned_shown);
        check(free_drawn == free_models, "every button model without a scripted ancestor is drawn at rest (" + std::to_string(free_drawn) + " of "
                                             + std::to_string(free_models) + ")");
        check(owned_out_of_bake == owned_models && (level != "mpl_arena_a" || owned_models > 0),
              "every button model under a scripted ancestor is hidden in the game at rest, so the bake and the export leave it out, and is listed as "
              "script-placed, arena's arm-computer matchmaking button among them ("
                  + std::to_string(owned_out_of_bake) + " of " + std::to_string(owned_models) + ")");
        check(owned_shown == owned_models,
              "every script-placed button model is shown in the viewport where the file leaves it (" + std::to_string(owned_shown) + " of "
                  + std::to_string(owned_models) + ")");
        {
            // The fold is the user's Hide, as View > Script-placed buttons sets it.
            const auto user_hidden = [&] {
                u32 n = 0;
                for (const u32 p : owned_placements) n += (renderer.live_scene().scene().instances[p].flags & render::kInstanceUserHidden) != 0;
                return n;
            };
            if (g_mutant != "script-placed-fold-skipped") renderer.set_user_hidden(owned_actors, {});
            const u32 folded = user_hidden();
            renderer.set_user_hidden({}, {});
            check(folded == owned_placements.size() && user_hidden() == 0,
                  "Hide folds every script-placed button model out of the viewport and Show All brings it back (" + std::to_string(folded) + " of "
                      + std::to_string(owned_placements.size()) + " folded, " + std::to_string(user_hidden()) + " left hidden)");
        }
        if (button_view)
            if (const std::optional<render::FlyCamera> close = camera_facing(mesh, button_view->first, button_view->second, 1.2f, 1.6f, true)) {
                renderer.set_view_layers(render::kViewMarkers);
                settle(*close);
                Result<render::CapturedFrame> frame = renderer.capture(*close, 960, 540, render::CaptureOptions{true, true});
                renderer.set_view_layers(render::kViewMarkers | render::kViewMarkerCubes);
                u64 px_drawn = 0;
                if (frame.ok()) {
                    const render::CapturedFrame& f = frame.value();
                    for (std::size_t px = 0; px < f.draw_ids.size(); ++px)
                        px_drawn += f.draw_ids[px] == button_view->first + 1 || (px < f.translucent_draw_ids.size() && f.translucent_draw_ids[px] == button_view->first + 1);
                }
                std::printf("      button batch %u (material %s, type %u blend %u) covers %llu pixels of its close-up\n", button_view->first,
                            hex(mesh.batches[button_view->first].material).c_str(), materials.batch_pass[button_view->first].material_type,
                            materials.batch_pass[button_view->first].blend_mode, static_cast<unsigned long long>(px_drawn));
                if (frame.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_button.png"), frame.value());
            }

        // The geometry button farthest down the arena (a spawn-room terminal) must draw where it stands.
        std::optional<u32> terminal;
        for (u32 a = 0; a < actors.size(); ++a)
            if (has_system(actors[a], button_system) && !modelled_actors.contains(a)
                && (!terminal || std::fabs(scene.actor_world[a].m[11]) > std::fabs(scene.actor_world[*terminal].m[11])))
                terminal = a;
        if (terminal) {
            const Vec3 at{scene.actor_world[*terminal].m[3], scene.actor_world[*terminal].m[7], scene.actor_world[*terminal].m[11]};
            std::vector<std::tuple<f32, u32, u32>> nearby;   // (box size, batch, instance)
            for (u32 b = 0; b < mesh.batches.size(); ++b) {
                const render::MeshBatch& batch = mesh.batches[b];
                if (batch.instance_count == 0) continue;
                Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
                for (u32 k = 0; k < batch.index_count; ++k) {
                    const f32* q = mesh.vertices[static_cast<std::size_t>(batch.base_vertex + static_cast<i64>(mesh.indices[batch.first_index + k]))].pos;
                    lo = {std::min(lo.x, q[0]), std::min(lo.y, q[1]), std::min(lo.z, q[2])};
                    hi = {std::max(hi.x, q[0]), std::max(hi.y, q[1]), std::max(hi.z, q[2])};
                }
                for (u32 k = 0; k < batch.instance_count; ++k) {
                    const u32 inst = batch.first_instance + k;
                    if (inst >= mesh.instances.size()) continue;
                    const f32* w = mesh.instances[inst].world;
                    Vec3 wlo{1e30f, 1e30f, 1e30f}, whi{-1e30f, -1e30f, -1e30f};
                    for (u32 corner = 0; corner < 8; ++corner) {
                        const f32 x = corner & 1 ? hi.x : lo.x, y = corner & 2 ? hi.y : lo.y, z = corner & 4 ? hi.z : lo.z;
                        const Vec3 v{w[0] * x + w[1] * y + w[2] * z + w[3], w[4] * x + w[5] * y + w[6] * z + w[7], w[8] * x + w[9] * y + w[10] * z + w[11]};
                        wlo = {std::min(wlo.x, v.x), std::min(wlo.y, v.y), std::min(wlo.z, v.z)};
                        whi = {std::max(whi.x, v.x), std::max(whi.y, v.y), std::max(whi.z, v.z)};
                    }
                    constexpr f32 kReach = 0.3f;
                    if (at.x < wlo.x - kReach || at.x > whi.x + kReach || at.y < wlo.y - kReach || at.y > whi.y + kReach || at.z < wlo.z - kReach
                        || at.z > whi.z + kReach)
                        continue;
                    if (const f32 size = (whi.x - wlo.x) + (whi.y - wlo.y) + (whi.z - wlo.z); size <= 3.f) nearby.emplace_back(size, b, inst);
                }
            }
            // The mesh parts within reach of the button are its visual. Views from 1.5 m off along each horizontal axis,
            // looking at the button, keep the one where those parts cover the most pixels: some views start inside a wall.
            std::set<u32> visual_batches;
            for (const auto& [size, b, inst] : nearby) visual_batches.insert(b);
            u64 px_drawn = 0;
            std::string hit_batches;
            const Vec3 offsets[4] = {{1.5f, 0.3f, 0.f}, {-1.5f, 0.3f, 0.f}, {0.f, 0.3f, 1.5f}, {0.f, 0.3f, -1.5f}};
            for (const Vec3& off : offsets) {
                if (visual_batches.empty()) break;
                render::FlyCamera view;
                view.eye = {at.x + off.x, at.y + off.y, at.z + off.z};
                view.look_at(at);
                renderer.set_view_layers(render::kViewMarkers);
                settle(view);
                Result<render::CapturedFrame> frame = renderer.capture(view, 960, 540, render::CaptureOptions{true, true});
                renderer.set_view_layers(render::kViewMarkers | render::kViewMarkerCubes);
                if (!frame.ok()) continue;
                const render::CapturedFrame& f = frame.value();
                std::map<u32, u64> per_batch;
                for (std::size_t i = 0; i < f.draw_ids.size(); ++i) {
                    const u32 id = i < f.translucent_draw_ids.size() && visual_batches.contains(f.translucent_draw_ids[i] - 1) ? f.translucent_draw_ids[i] : f.draw_ids[i];
                    if (id != 0 && visual_batches.contains(id - 1)) ++per_batch[id - 1];
                }
                u64 px = 0;
                std::string hits;
                for (const auto& [b, n] : per_batch) {
                    px += n;
                    hits += " " + std::to_string(b) + ":" + std::to_string(n);
                }
                std::printf("      terminal button view from %+.1f %+.1f %+.1f: %llu pixels of its %zu nearby batches (batch:pixels%s)\n", off.x, off.y, off.z,
                            static_cast<unsigned long long>(px), visual_batches.size(), hits.c_str());
                if (px > px_drawn) {
                    px_drawn = px;
                    hit_batches = hits;
                    if (!out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_terminal_button.png"), f);
                }
            }
            std::printf("      terminal button actor %u at %.2f %.2f %.2f: best view %llu pixels (%s)\n", *terminal, at.x, at.y, at.z,
                        static_cast<unsigned long long>(px_drawn), hit_batches.c_str());
            check(px_drawn > 0, "the spawn-room terminal button's geometry draws at its position (" + std::to_string(px_drawn) + " pixels)");
        } else {
            check(level != "mpl_arena_a", "arena has geometry buttons without a model row");
        }
    }
    close_ups(true);
    renderer.set_game_ui(false);
    bind->reset_stats();
    const u64 pipelines_before = raster->stats().pipelines_created;
    Result<render::CapturedFrame> off = renderer.capture(*cam, 960, 540);
    check(bind->stats().matched > 0 && bind->stats().unready == bind->stats().matched, "with Game UI off every screen shows the neutral surface, not its test card");
    check(raster->stats().pipelines_created == pipelines_before, "with Game UI off no GUI pipeline is created");
    if (on.ok() && off.ok()) {
        const u64 differ = bytes_differing(on.value(), off.value());
        check(differ > 0, "the frame with the canvas differs from the frame with Game UI off (" + std::to_string(differ) + " bytes)");
        if (!out_dir.empty()) {
            (void)ui::write_png_file(out_dir / ("bind_" + level + "_scoreboard.png"), on.value());
            (void)ui::write_png_file(out_dir / ("bind_" + level + "_scoreboard_ui_off.png"), off.value());
        }
    }
    std::vector<render::FlyCamera> board_views{*cam};
    {
        const codecs::MaterialLawParams law = board->first < materials.batch_law.size() ? materials.batch_law[board->first] : codecs::MaterialLawParams{};
        const f32 past_fade = (law.flags & codecs::kLawFadeNear) != 0u ? std::max(law.near_start, law.near_end) + 1.f : 0.5f;
        if (const auto close = camera_facing(mesh, board->first, board->second, past_fade, 1.6f, true)) board_views.push_back(*close);
    }
    check(renderer.set_canvases(nullptr).ok(), "the canvas set is taken away");
    game_ui_off_is_main(renderer, session, *assets, board->first, board_views, out_dir, level);
    (void)renderer.set_canvases(set);
    renderer.set_canvas_shown_receivers(bind->shown_placements());
    renderer.set_game_ui(true);

    // The game substitutes per receiver: a batch whose placements want different canvases, or
    // some none, is drawn in runs, and each run binds what its placements want.
    if (mixed_view) {
        const std::optional<render::FlyCamera> mixed_cam = camera_facing(mesh, mixed_view->first, mixed_view->second, 4.f);
        if (check(mixed_cam.has_value(), "a camera faces a batch that mixes receivers")) {
            for (u32 f = 0; f < 30; ++f) (void)renderer.capture(*mixed_cam, 320, 180);
            bind->reset_stats();
            Result<render::CapturedFrame> frame = renderer.capture(*mixed_cam, 960, 540);
            const render::CanvasBindStats& mixed_stats = bind->stats();
            check(frame.ok() && mixed_stats.split > 0 && mixed_stats.remapped > 0 && mixed_stats.matched == mixed_stats.remapped,
                  "a batch that mixes receivers draws in runs, each with its own placements' canvas or texture (" + std::to_string(mixed_stats.split)
                      + " split batches, " + std::to_string(mixed_stats.remapped) + " canvas binds)");
            if (frame.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_mixed.png"), frame.value());
        }
    }

    // A marker cube never covers a canvas: every pixel a batch showing a canvas draws with the cubes off is
    // still its own with them on.
    {
        std::set<u32> canvas_batches;
        std::set<ActorId> shown_actors;
        const std::span<const u32> shown_list = bind->shown_placements();
        const auto all_instances_shown = [&](u32 b) {
            const render::MeshBatch& batch = mesh.batches[b];
            for (u32 k = 0; k < batch.instance_count; ++k)
                if (!std::binary_search(shown_list.begin(), shown_list.end(), mesh.instances[batch.first_instance + k].pad)) return false;
            return true;
        };
        for (const u32 p : shown_list) {
            if (const auto bp = batches_of_placement.find(p); bp != batches_of_placement.end())
                for (const auto& [b, inst] : bp->second)
                    if (all_instances_shown(b)) canvas_batches.insert(b);
            if (p < scene.placement_actor.size() && scene.placement_actor[p] < scene.actor_ids.size()) shown_actors.insert(scene.actor_ids[scene.placement_actor[p]]);
        }
        // The close-ups judge; the wide view from the arena's middle is reported, since other actors' markers
        // stand between it and the board (an in-game check decides whether that matters).
        std::vector<render::FlyCamera> views;
        for (const auto& [canvas, view] : receiver_view)
            if (const auto close = camera_facing(mesh, view.first, view.second, 1.f, 1.6f, true)) views.push_back(*close);
        u64 receiver_pixels = 0;
        u64 covered = 0;
        for (const render::FlyCamera& view : views) {
            renderer.set_view_layers(render::kViewMarkers);
            Result<render::CapturedFrame> bare = renderer.capture(view, 480, 270, render::CaptureOptions{false, true});
            renderer.set_view_layers(render::kViewMarkers | render::kViewMarkerCubes);
            Result<render::CapturedFrame> cubes = renderer.capture(view, 480, 270, render::CaptureOptions{false, true});
            if (!check(bare.ok() && cubes.ok(), "the marker views capture")) break;
            const std::vector<u32>& ids = bare.value().draw_ids;
            for (std::size_t px = 0; px < ids.size(); ++px) {
                const u32 id = ids[px];
                if (id == 0 || id == ~0u || !canvas_batches.contains(id - 1)) continue;
                ++receiver_pixels;
                covered += cubes.value().draw_ids[px] != id;
            }
            if (covered > 0 && !out_dir.empty()) {
                (void)ui::write_png_file(out_dir / ("bind_" + level + "_marker_over_canvas.png"), cubes.value());
                break;
            }
        }
        check(receiver_pixels > 0 && covered == 0, "no marker cube covers a canvas on a receiver (" + std::to_string(covered) + " of "
                                                       + std::to_string(receiver_pixels) + " receiver pixels covered in " + std::to_string(views.size()) + " views)");
        {
            renderer.set_view_layers(render::kViewMarkers);
            Result<render::CapturedFrame> bare = renderer.capture(*cam, 480, 270, render::CaptureOptions{false, true});
            renderer.set_view_layers(render::kViewMarkers | render::kViewMarkerCubes);
            Result<render::CapturedFrame> cubes = renderer.capture(*cam, 480, 270, render::CaptureOptions{false, true});
            std::map<u32, u64> by_cover;   // covering draw id -> pixels
            u64 wide_pixels = 0;
            for (std::size_t px = 0; bare.ok() && cubes.ok() && px < bare.value().draw_ids.size(); ++px) {
                const u32 id = bare.value().draw_ids[px];
                if (id == 0 || id == ~0u || !canvas_batches.contains(id - 1)) continue;
                ++wide_pixels;
                if (cubes.value().draw_ids[px] != id) ++by_cover[cubes.value().draw_ids[px]];
            }
            std::string covers;
            for (const auto& [id, n] : by_cover) covers += " id " + std::to_string(id) + ": " + std::to_string(n) + " px;";
            std::printf("      wide view: %llu canvas pixels, covered by marker draws:%s\n", static_cast<unsigned long long>(wide_pixels), covers.empty() ? " none" : covers.c_str());
            if (!by_cover.empty() && cubes.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_marker_over_canvas_wide.png"), cubes.value());
        }
        // An actor whose marker is hidden is selected by clicking the canvas mesh that replaced it.
        const render::LiveScene& live = renderer.live_scene();
        std::set<ActorId> receiver_actors;
        for (const render::CanvasDraw& d : set->draws)
            if (d.mode == render::CanvasDrawMode::Override)
                for (const u32 p : d.placements)
                    if (p < scene.placement_actor.size() && scene.placement_actor[p] < scene.actor_ids.size()) receiver_actors.insert(scene.actor_ids[scene.placement_actor[p]]);
        std::string kept_markers;
        u32 kept = 0;
        for (u32 p = 0; p < live.document_placements(); ++p) {
            if (!live.is_marker(p) || scene.placement_actor[p] >= scene.actor_ids.size()) continue;
            const ActorId actor = scene.actor_ids[scene.placement_actor[p]];
            if (!receiver_actors.contains(actor) || shown_actors.contains(actor)) continue;
            ++kept;
            if (kept <= 40) kept_markers += ' ' + std::to_string(p);
        }
        std::printf("      %u receiver actors' markers stay drawn: their canvas shows on no mesh of theirs (markers%s)\n", kept, kept_markers.c_str());
        u32 markers = 0;
        u32 picked = 0;
        for (u32 p = 0; p < live.document_placements(); ++p) {
            if (!live.is_marker(p) || scene.placement_actor[p] >= scene.actor_ids.size()) continue;
            const ActorId actor = scene.actor_ids[scene.placement_actor[p]];
            if (!shown_actors.contains(actor)) continue;
            ++markers;
            bool hit_actor = false;
            for (const u32 placement : scene_placements(scene, actor)) {
                const auto bp = batches_of_placement.find(placement);
                if (placement == p || bp == batches_of_placement.end()) continue;
                for (const auto& [b, inst] : bp->second) {
                    const std::optional<render::FlyCamera> eye = camera_facing(mesh, b, inst, 2.f);
                    if (!eye) continue;
                    const std::optional<render::PickHit> hit = renderer.pick(render::Ray{eye->eye, eye->forward()});
                    hit_actor = hit_actor || (hit && hit->actor == actor);
                }
            }
            picked += hit_actor;
            if (!hit_actor) {
                std::string tried;
                for (const u32 placement : scene_placements(scene, actor)) {
                    const auto bp = batches_of_placement.find(placement);
                    tried += ' ' + std::to_string(placement) + "(" + std::to_string(bp == batches_of_placement.end() ? 0 : bp->second.size()) + ")";
                    if (placement == p || bp == batches_of_placement.end()) continue;
                    for (const auto& [b, inst] : bp->second)
                        if (const auto eye = camera_facing(mesh, b, inst, 2.f))
                            if (const auto hit = renderer.pick(render::Ray{eye->eye, eye->forward()}))
                                tried += " batch " + std::to_string(b) + " hits actor " + std::to_string(static_cast<u32>(hit->actor)) + " at " + std::to_string(hit->distance);
                }
                std::printf("      marker %u (actor %u) not picked through its mesh; placements (batch instances):%s\n", p, static_cast<u32>(actor), tried.c_str());
            }
        }
        check(markers > 0 && markers == live.canvas_receiver_markers(), "the hidden markers are those of actors whose canvas shows on their mesh ("
                                                    + std::to_string(live.canvas_receiver_markers()) + " hidden, " + std::to_string(markers) + " expected)");
        check(markers > 0 && picked == markers, "every canvas receiver with its marker hidden is picked through its canvas mesh (" + std::to_string(picked)
                                                    + " of " + std::to_string(markers) + ")");
    }

    // A receiver whose material holds its canvas texture only in a pass map (a layered emissive map): the game swaps
    // the texture wherever the material holds it, so the canvas draws there too.
    if (check(pass_map_view.has_value(), "a receiver holds its canvas texture only in a pass map (" + std::to_string(rows_pass_map) + " rows)")) {
        const u32 placement = mesh.instances[pass_map_view->second].pad;
        const std::span<const u32> shown = bind->shown_placements();
        check(std::binary_search(shown.begin(), shown.end(), placement), "the pass-map receiver's placement " + std::to_string(placement) + " counts as showing its canvas");
        const codecs::MaterialLawParams law = pass_map_view->first < materials.batch_law.size() ? materials.batch_law[pass_map_view->first] : codecs::MaterialLawParams{};
        const f32 past_fade = (law.flags & codecs::kLawFadeNear) != 0u ? std::max(law.near_start, law.near_end) + 1.f : 0.5f;
        if (const auto eye = camera_facing(mesh, pass_map_view->first, pass_map_view->second, past_fade, 1.6f, true)) {
            settle(*eye);
            Result<render::CapturedFrame> with = renderer.capture(*eye, 960, 540);
            const u32 rows_drawn = renderer.stats().canvas_pass_rows, rows_dropped = renderer.stats().canvas_pass_rows_dropped;
            auto refused = std::make_shared<render::CanvasSet>(*set);
            for (render::CanvasDraw& d : refused->draws)
                if (d.canvas == pass_map_canvas) d.texture = 0;
            (void)renderer.set_canvases(refused);
            for (u32 f = 0; f < 10; ++f) (void)renderer.capture(*eye, 320, 180);
            Result<render::CapturedFrame> own = renderer.capture(*eye, 960, 540);
            (void)renderer.set_canvases(set);
            renderer.set_canvas_shown_receivers(bind->shown_placements());
            const u64 differ = with.ok() && own.ok() ? bytes_differing(with.value(), own.value()) : 0;
            std::printf("      pass-map receiver: batch %u placement %u texture %s canvas %s: %u canvas pass rows (%u dropped), %llu bytes differ from its own texture\n",
                        pass_map_view->first, placement, hex(pass_map_texture).c_str(), hex(set->canvases[pass_map_canvas]->canvas).c_str(), rows_drawn,
                        rows_dropped, static_cast<unsigned long long>(differ));
            check(rows_drawn > 0 && rows_dropped == 0, "the pass-map receiver draws with a pass row holding its canvas RT");
            check(differ > 0, "the pass-map receiver (batch " + std::to_string(pass_map_view->first) + ") draws its canvas, not its own texture");
            if (with.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_pass_map.png"), with.value());
            if (own.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_pass_map_own_texture.png"), own.value());
        } else {
            check(false, "a camera faces the pass-map receiver");
        }
    }

    // The placeholder card's receivers: a wide view of one, with every canvas in.
    for (const render::CanvasDraw& d : set->draws) {
        if (d.mode != render::CanvasDrawMode::Override || d.texture != kPlaceholderCard || !set->canvases[d.canvas] || d.placements.empty()) continue;
        const auto bp = batches_of_placement.find(d.placements.front());
        if (bp == batches_of_placement.end()) continue;
        const auto hit = std::find_if(bp->second.begin(), bp->second.end(), [&](const auto& e) {
            const BatchSlots s = slots_of(materials, e.first);
            return s.base == d.texture || s.emissive == d.texture;
        });
        if (hit == bp->second.end()) continue;
        const std::optional<render::FlyCamera> card_cam = camera_facing(mesh, hit->first, hit->second, 4.f);
        if (!card_cam) continue;
        for (u32 f = 0; f < 60; ++f) (void)renderer.capture(*card_cam, 320, 180);
        bind->reset_stats();
        Result<render::CapturedFrame> card = renderer.capture(*card_cam, 960, 540);
        check(card.ok() && bind->stats().remapped > 0 && bind->stats().matched == bind->stats().remapped,
              "a placeholder-card receiver (canvas " + hex(set->canvases[d.canvas]->canvas) + ") draws its canvas, not the card");
        if (card.ok() && !out_dir.empty()) (void)ui::write_png_file(out_dir / ("bind_" + level + "_card.png"), card.value());
        break;
    }
}

}  // namespace

// --screens (SCREENUI P1/P1b): the product bind (ui::bind_level_canvases) and the screen catalog on one level. On
// mpl_lobby_b2 every kiosk page finds a surface that samples its texture, the bind shows it, and each page of a
// multi-page kiosk can be picked and drawn. Prints the catalog's coverage table.
std::optional<std::pair<u32, u32>> batch_instance_of(const render::MeshScene& mesh, const render::MaterialScene& materials, u32 placement, u64 texture) {
    for (u32 b = 0; b < mesh.batches.size(); ++b) {
        bool samples = false;
        for (const u32 t : materials.canvas_slots(b)) samples = samples || (t < materials.textures.size() && materials.textures[t].asset == texture);
        if (!samples) continue;
        for (u32 i = 0; i < mesh.batches[b].instance_count; ++i) {
            const std::size_t slot = std::size_t{mesh.batches[b].first_instance} + i;
            if (slot < mesh.instances.size() && mesh.instances[slot].pad == placement) return std::pair<u32, u32>{b, static_cast<u32>(slot)};
        }
    }
    return std::nullopt;
}

// The canvas the export ships for `shown`, an actor's own copy.
std::vector<u8> shipped_canvas(const model::Document& doc, u64 shown) {
    const std::array<u64, 1> one{shown};
    Result<std::vector<EditedCanvas>> made = edited_canvas_copies(doc, test::corpus_dir(), one);
    if (made.ok())
        for (EditedCanvas& canvas : made.value())
            if (canvas.asset == shown) return std::move(canvas.bytes);
    return {};
}

// A text on a kiosk page: the edit gives the panel its own canvas, which ships with the new text, the same after save
// and reopen, and the screen is still known by the game canvas it came from.
void kiosk_text_edit(const std::string& level) {
    const Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(fs::path(ECHO_SOURCE_DIR) / "registry/level_roster.tsv");
    if (!check(roster.ok(), "kiosk text: the level roster reads")) return;
    persist::install_level_roster(roster.value());
    ui::EditorController c;
    c.session().set_corpus(test::corpus_dir());
    if (!check(c.open_stock_level(test::corpus_dir(), level).ok(), "kiosk text: the level opens")) return;
    const ui::CanvasRowSet rows = ui::canvas_rows(c.document());
    std::set<u64> panels;
    for (const ui::KioskPageRow& page : ui::kiosk_pages(c.document())) panels.insert(page.panels.begin(), page.panels.end());
    const ui::CanvasRow* target = nullptr;
    u64                  element = 0;
    const auto           files = canvas_files(test::corpus_dir());
    for (const ui::CanvasRow& row : rows.rows) {
        const model::Actor* actor = model::find_actor(c.document(), row.actor);
        if (target != nullptr || actor == nullptr || row.row != 0 || !panels.contains(static_cast<u64>(actor->nodeid))) continue;
        const auto file = files.find(row.canvas);
        if (file == files.end()) continue;
        std::ifstream in(file->second, std::ios::binary);
        const Result<codecs::CanvasDoc> canvas = codecs::decode_canvas(std::vector<u8>{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()});
        if (!canvas.ok()) continue;
        for (const codecs::CanvasElement& e : canvas.value().elements)
            for (const codecs::CanvasField& f : e.fields)
                if (target == nullptr && f.path == "text" && f.width > 7) target = &row, element = e.name_sym;
    }
    if (!check(target != nullptr, "kiosk text: a kiosk page has a text to change")) return;
    const ActorId panel = target->actor;
    const u64     stock = target->canvas;
    Result<persist::AuthoredCommand> cmd =
        persist::author_actor_canvas_edits(c.document(), panel, {{element, "text", model::canvas_text_bytes("KIOSK!")}}, "Edit screen text");
    if (!check(cmd.ok() && c.submit_command(std::move(cmd.value()), "Edit screen text").ok(), "kiosk text: the edit is one command")) return;
    u64 shown = 0;
    for (const ui::CanvasRow& row : ui::canvas_rows(c.document()).rows)
        if (row.actor == panel && row.row == 0) shown = row.canvas;
    check(shown != stock && model::canvas_source(c.document(), shown) == stock, "kiosk text: the edited screen is still known by its game canvas");
    const std::vector<u8> shipped = shipped_canvas(c.document(), shown);
    check(std::string_view(reinterpret_cast<const char*>(shipped.data()), shipped.size()).find("KIOSK!") != std::string_view::npos,
          "kiosk text: the export ships the panel's canvas with the new text");

    std::error_code ec;
    const fs::path  project = fs::temp_directory_path() / ("kiosk_text_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".emk2");
    std::vector<u8> reshipped;
    if (check(c.save_project(project).ok(), "kiosk text: the project saves")) {
        ui::EditorController again;
        again.session().set_corpus(test::corpus_dir());
        const Status reopened = again.open_project(project);
        for (const Diagnostic& d : reopened.diagnostics()) std::printf("      %s %s\n", d.code.c_str(), d.message.c_str());
        if (check(reopened.ok(), "kiosk text: the project opens again")) reshipped = shipped_canvas(again.document(), shown);
    }
    fs::remove(project, ec);
    check(!shipped.empty() && reshipped == shipped, "kiosk text: saved and reopened, the export ships the same canvas");
}

void screens_run(const std::string& level, const fs::path& out_dir) {
    auto created = render::PreviewRenderer::create(render::PreviewOptions{});
    if (!check(created.ok(), "renderer created")) return;
    render::PreviewRenderer& renderer = *created.value();
    render::CanvasRaster*    raster = render::canvas_raster_of(renderer);
    render::CanvasBind*      bind = render::canvas_bind_of(renderer);
    if (!check(raster != nullptr && bind != nullptr, "the preview made and registered its canvas raster and bind")) return;
    ui::CanvasCorpus corpus(test::corpus_dir());
    raster->set_sources(corpus.sources());

    ui::EditorSession session;
    session.load_names(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/symbol_pool.txt");
    session.add_level_roster(fs::path(ECHO_SOURCE_DIR) / "recon/name_recovery/level_names.json");
    std::unique_ptr<ui::ViewportAssets> assets;
    bool opened = session.open_stock_level(test::corpus_dir(), level).ok();
    if (opened) {
        assets = std::make_unique<ui::ViewportAssets>(session.corpus(), session.settings().level_name,
                                                      [&session](std::vector<u8>& out) { return importers::document_static_instances(session.document(), out); },
                                                      &session.document());
        opened = load_level(renderer, session, session.document(), *assets);
    }
    if (!check(opened, level + " opens and loads")) return;
    const model::Document&       doc = session.document();
    const render::MeshScene&     mesh = renderer.live_scene().mesh();
    const render::MaterialScene& materials = renderer.material_scene();
    const ui::CanvasRowSet       rows = ui::canvas_rows(doc);
    const ui::LaunchNames        names = [&session] {
        return foundation::IdNamerSources{ui::snapshot_id_names(session.document(), session.names()), ui::game_name_source(session.names_shared())};
    };

    std::set<std::pair<u32, u64>> sampled;   // (placement, texture) pairs some drawn batch samples in a canvas slot
    for (u32 b = 0; b < mesh.batches.size(); ++b)
        for (const u32 t : materials.canvas_slots(b))
            for (u32 i = 0; t < materials.textures.size() && i < mesh.batches[b].instance_count; ++i)
                if (const std::size_t slot = std::size_t{mesh.batches[b].first_instance} + i; slot < mesh.instances.size())
                    sampled.insert({mesh.instances[slot].pad, materials.textures[t].asset});
    u32 no_target = 0;
    std::vector<f32> nearest_surface;
    for (const ui::CanvasRow& row : rows.rows) {
        if (row.mode != ui::CanvasMode::Override || row.canvas == 0 || row.duplicate_of != ui::CanvasRow::kNone || !row.receiver || row.texture == 0) continue;
        const std::vector<u32> own = scene_placements(renderer.scene(), *row.receiver);
        if (std::any_of(own.begin(), own.end(), [&](u32 p) { return sampled.contains({p, row.texture}); })) continue;
        ++no_target;
        // Measured, not judged: how far the nearest surface sampling this texture sits from the row's actor.
        const render::SceneData& scene = renderer.scene();
        const auto a = std::find(scene.actor_ids.begin(), scene.actor_ids.end(), row.actor);
        if (a == scene.actor_ids.end()) continue;
        const Vec3 from = render::affine_translation(scene.actor_world[static_cast<std::size_t>(a - scene.actor_ids.begin())]);
        f32 best = 1e30f;
        for (const auto& [placement, texture] : sampled) {
            if (texture != row.texture || placement >= scene.placement_actor.size()) continue;
            const Vec3 at = render::affine_translation(scene.actor_world[scene.placement_actor[placement]]);
            best = std::min(best, std::sqrt((at.x - from.x) * (at.x - from.x) + (at.y - from.y) * (at.y - from.y) + (at.z - from.z) * (at.z - from.z)));
        }
        nearest_surface.push_back(best);
    }
    std::sort(nearest_surface.begin(), nearest_surface.end());
    if (!nearest_surface.empty())
        std::printf("      nearest surface sampling their texture: %.2f m (closest row) .. %.2f m (median), %zu rows with none at all\n", nearest_surface.front(),
                    nearest_surface[nearest_surface.size() / 2], static_cast<std::size_t>(std::count(nearest_surface.begin(), nearest_surface.end(), 1e30f)));
    const std::vector<ui::PointerMeshRow> meshes = ui::pointer_meshes(doc);
    ui::LevelCanvases bound = ui::bind_level_canvases(renderer, doc, corpus, names, {}, meshes);
    f32 nearest = 1e30f, farthest = 0.f;
    for (const ui::KioskTarget& t : bound.kiosk_targets) {
        nearest = std::min(nearest, t.distance);
        farthest = std::max(farthest, t.distance);
    }
    std::set<u32> kiosk_placements;
    for (const ui::KioskTarget& t : bound.kiosk_targets) kiosk_placements.insert(t.placement);
    std::printf("      %s: %u Override rows whose receiver never samples their texture; %zu find a kiosk surface (%zu distinct, %.2f..%.2f m), %u none within %.1f m\n",
                level.c_str(), no_target, bound.kiosk_targets.size(), kiosk_placements.size(), bound.kiosk_targets.empty() ? 0.f : nearest, farthest,
                bound.kiosk_unmatched, ui::kKioskReach);
    check(bound.kiosk_targets.size() + bound.kiosk_unmatched + bound.kiosk_curved == no_target, "every model-less Override row is tried as a kiosk page");
    u32 untextured = 0;
    for (const ui::KioskTarget& t : bound.kiosk_targets)
        untextured += !batch_instance_of(mesh, materials, t.placement, rows.rows[t.row].texture).has_value();
    check(untextured == 0, "every kiosk page shows on a placement whose material samples its texture (" + std::to_string(untextured) + " do not)");
    const std::span<const u32> shown = bind->shown_placements();
    const bool all_shown = std::all_of(kiosk_placements.begin(), kiosk_placements.end(), [&](u32 p) { return std::binary_search(shown.begin(), shown.end(), p); });
    check(all_shown, "the bind shows a canvas on every kiosk surface");

    const ui::MenuCanvases menus = ui::menu_canvases(corpus);
    const ui::ScreenCatalog catalog = ui::build_screen_catalog(rows, bound, shown, corpus, menus);
    const std::vector<u32>  shown_first(shown.begin(), shown.end());   // the bind's span may move on a rebind
    std::map<ui::ScreenWhere, std::pair<u32, u32>> by_where;   // entries, buttons
    for (const ui::ScreenEntry& e : catalog.level) {
        ++by_where[e.where].first;
        by_where[e.where].second += e.buttons;
    }
    std::printf("      coverage %s: %zu screens, %zu page groups\n", level.c_str(), catalog.level.size(), bound.pages.size());
    for (const auto& [where, n] : by_where) std::printf("        %-20s %4u screens, %4u buttons\n", ui::screen_where_label(where), n.first, n.second);
    // P6: every canvas row of the level against the catalog. A row the bind made no draw for is "Unlisted".
    {
        std::set<std::pair<u32, u32>> listed;   // (actor, row ordinal)
        for (const ui::ScreenEntry& e : catalog.level)
            if (e.actor) listed.insert({static_cast<u32>(*e.actor), e.actor_row});
        u32 rows_total = 0, unlisted = 0;
        std::FILE* tsv = nullptr;
        if (!out_dir.empty()) {
            fs::create_directories(out_dir);
            if (fopen_s(&tsv, (out_dir / ("coverage_" + level + ".tsv")).string().c_str(), "w") != 0) tsv = nullptr;
        }
        const auto actor_name = [&](std::optional<ActorId> id) -> std::string {
            const model::Actor* a = id ? model::find_actor(doc, *id) : nullptr;
            return a != nullptr ? a->name : std::string("-");
        };
        if (tsv != nullptr) std::fprintf(tsv, "where\tcanvas\tactor\tpage\treason\n");
        for (const ui::ScreenEntry& e : catalog.level)
            if (tsv != nullptr)
                std::fprintf(tsv, "%s\t%016llx\t%s\t%u/%u\t%s\n", ui::screen_where_label(e.where), static_cast<unsigned long long>(e.canvas),
                             actor_name(e.actor).c_str(), e.page, e.pages, e.reason.c_str());
        for (const ui::CanvasRow& row : rows.rows) {
            if (row.canvas == 0 || row.duplicate_of != ui::CanvasRow::kNone) continue;
            ++rows_total;
            if (listed.contains({static_cast<u32>(row.actor), row.row})) continue;
            ++unlisted;
            if (tsv != nullptr)
                std::fprintf(tsv, "Unlisted\t%016llx\t%s\t-\tmode %s, receiver %s, texture %016llx\n", static_cast<unsigned long long>(row.canvas),
                             actor_name(row.actor).c_str(), row.mode == ui::CanvasMode::Free ? "Free" : "Override", row.receiver ? "yes" : "no",
                             static_cast<unsigned long long>(row.texture));
        }
        if (tsv != nullptr) std::fclose(tsv);
        std::printf("      coverage %s: %u canvas rows, %u unlisted (no draw), %zu shared rows\n", level.c_str(), rows_total, unlisted, rows.shared.size());
    }
    u32 menu_buttons = 0, main_buttons = 0, library_buttons = 0;
    for (const ui::ScreenEntry& e : catalog.menus) (e.where == ui::ScreenWhere::MenuLevel ? menu_buttons : main_buttons) += e.buttons;
    for (const ui::ScreenEntry& e : catalog.library) library_buttons += e.buttons;
    std::printf("      menus: %zu in-game (%u buttons), %zu main-menu only (%u buttons, locked); library %zu canvases, %u buttons\n", menus.ingame.size(),
                menu_buttons, menus.main_only.size(), main_buttons, catalog.library.size(), library_buttons);
    // S4's two canvases (L24): one only the in-game menu loads, one only the main menu loads.
    check(std::find(menus.ingame.begin(), menus.ingame.end(), 0xE6959925ECE1CD2Dull) != menus.ingame.end() &&
              std::find(menus.main_only.begin(), menus.main_only.end(), 0x9162798FE38F0CB1ull) != menus.main_only.end(),
          "the menu load lists put S4's in-game canvas in the in-game group and its main-menu canvas in the locked group");
    check(!menus.main_only.empty() && std::all_of(catalog.menus.begin(), catalog.menus.end(), [](const ui::ScreenEntry& e) {
              return e.editable == (e.where == ui::ScreenWhere::MenuLevel) && !e.reason.empty();
          }), "main-menu-only canvases are listed locked with a reason; in-game menus are editable");
    check(catalog.library.size() == corpus.canvases.size() && library_buttons == 510, "the library lists every stock canvas and its 510 pointer buttons");
    u32 level_drawn = by_where[ui::ScreenWhere::Drawn].first, level_pages = by_where[ui::ScreenWhere::Page].first;
    check(level_drawn + level_pages > 0, "the catalog finds drawn screens on " + level);
    if (level == "mpl_arena_a") {
        // Panel canvas 3116's screen texture sits in its material's unsampled layer2_emissive_map (SCREENUI-37).
        const auto panel_drawn = std::count_if(catalog.level.begin(), catalog.level.end(), [](const ui::ScreenEntry& e) {
            return e.canvas == 0x31166977834d8960ull && e.where == ui::ScreenWhere::Drawn;
        });
        std::printf("      arena panel canvas 31166977834d8960: %td rows drawn\n", panel_drawn);
        check(panel_drawn == 20, "arena panel canvas 3116 draws its 20 world rows on the held-texture face");
    }
    // SCREENS-KIOSK: the 34dfbe67 screens re-texture a CModelCR that nothing shows at rest (model 8F2647797E5E5A01).
    // The preview shows a canvas receiver's model, so each of these rows draws on it.
    {
        u32 surface_rows = 0, surface_drawn = 0;
        for (const ui::ScreenEntry& e : catalog.level) {
            if (e.canvas != 0x7c1e219c1c7d670bull && e.canvas != 0x6611f007aa7fd7d6ull) continue;
            ++surface_rows;
            surface_drawn += e.where == ui::ScreenWhere::Drawn;
        }
        std::printf("      screen-surface canvases 7c1e219c/6611f007: %u of %u rows drawn\n", surface_drawn, surface_rows);
        check(surface_drawn == surface_rows, "every screen on a model shown only by its canvas override draws");
    }
    // S1-b census (printed, not judged): how stock scripts address canvas elements. A script param of the
    // assetelement table names (canvas, element); a button branch keyed that way retargets by its instance row.
    {
        u32 instances = 0, element_params = 0, on_canvas = 0, on_prim = 0, on_button = 0;
        std::set<u64> scripts;
        for (const model::Actor& actor : doc.actors)
            for (const script::ScriptInstanceView& inst : script::script_instances(doc, actor.id)) {
                ++instances;
                for (const script::ScriptParam& param : inst.params) {
                    const auto* v = std::get_if<script::AssetElementValue>(&param.value);
                    if (v == nullptr || param.source != script::ScriptParam::Source::Row) continue;
                    ++element_params;
                    const auto canvas = corpus.canvases.find(v->asset_lo);
                    if (canvas == corpus.canvases.end()) continue;
                    ++on_canvas;
                    scripts.insert(inst.asset);
                    for (u32 prim = 0; prim < canvas->second.prims.size(); ++prim) {
                        if (canvas->second.prims[prim].name != v->element_name) continue;
                        ++on_prim;
                        for (const codecs::UiBehaviour& b : canvas->second.behaviours)
                            if (b.prim == prim && b.type == ui::r15_pointer_interact_type()) {
                                ++on_button;
                                break;
                            }
                        break;
                    }
                }
            }
        std::printf("      S1-b census %s: %u script instances, %u assetelement rows, %u name a stock canvas (%zu scripts), %u a prim on it, %u a pointer button\n",
                    level.c_str(), instances, element_params, on_canvas, scripts.size(), on_prim, on_button);
    }
    // Pages bound on shared surfaces: picking any page leaves it the only one bound there.
    const std::vector<ui::ScreenPageGroup> groups = bound.pages;
    u32 picked = 0, pages_total = 0;
    for (const ui::ScreenPageGroup& g : groups)
        for (u32 k = 0; k < g.draws.size(); ++k) {
            ++pages_total;
            const ui::LevelCanvases with = ui::bind_level_canvases(renderer, doc, corpus, names, {bound.draw_pick[g.draws[k]]}, meshes);
            bool only_k = true;
            for (u32 j = 0; j < g.draws.size(); ++j) only_k = only_k && with.set->draws[g.draws[j]].placements.empty() == (j != k);
            picked += only_k;
        }
    std::printf("      %zu bound page groups, %u of %u pages pickable\n", groups.size(), picked, pages_total);
    check(picked == pages_total, "every page of a shared surface can be picked and is then the only one bound");
    // The page switcher: each page the level does not show first, picked, is drawn with its own canvas, and exactly
    // one page that was drawn (the one it replaces) is not, by the catalog's own Drawn rule. Picks are editor state only.
    const auto drawn_rows = [&](const ui::LevelCanvases& b) {
        std::set<u32> out;
        for (const ui::ScreenEntry& x : ui::build_screen_catalog(rows, b, shown_first, corpus, menus).level)
            if (x.where == ui::ScreenWhere::Drawn && x.row != ui::ScreenEntry::kNoRow) out.insert(x.row);
        return out;
    };
    const std::set<u32> drawn_first = drawn_rows(bound);
    u32 page_entries = 0, switched = 0;
    for (const ui::ScreenEntry& e : catalog.level) {
        if (e.where != ui::ScreenWhere::Page) continue;
        ++page_entries;
        const auto at = std::find(bound.draw_row.begin(), bound.draw_row.end(), e.row);
        if (at == bound.draw_row.end()) continue;
        const std::size_t i = static_cast<std::size_t>(at - bound.draw_row.begin());
        const ui::LevelCanvases with = ui::bind_level_canvases(renderer, doc, corpus, names, {bound.draw_pick[i]}, meshes);
        const std::set<u32> drawn_now = drawn_rows(with);
        std::vector<u32>    gone, added;
        std::set_difference(drawn_first.begin(), drawn_first.end(), drawn_now.begin(), drawn_now.end(), std::back_inserter(gone));
        std::set_difference(drawn_now.begin(), drawn_now.end(), drawn_first.begin(), drawn_first.end(), std::back_inserter(added));
        const render::CanvasDraw&  now = with.set->draws[i];
        const render::CanvasQuads* quads = now.canvas < with.set->canvases.size() ? with.set->canvases[now.canvas].get() : nullptr;
        const bool ok = added == std::vector<u32>{e.row} && gone.size() == 1 && quads != nullptr && quads->canvas == e.canvas;
        switched += ok ? 1 : 0;
        if (!ok && page_entries - switched <= 3)
            std::printf("        page row %u (canvas %016llx): %zu draws added, %zu gone, canvas %016llx\n", e.row,
                        static_cast<unsigned long long>(e.canvas), added.size(), gone.size(),
                        static_cast<unsigned long long>(quads != nullptr ? quads->canvas : 0));
    }
    const u32 screens_total = static_cast<u32>(catalog.level.size());
    std::printf("      coverage %s: %u of %u screens drawn as the level first shows them; %u of %u with the page switcher (%u pages)\n",
                level.c_str(), level_drawn, screens_total, level_drawn + switched, screens_total, page_entries);
    check(switched == page_entries, "the page switcher draws each of the " + std::to_string(page_entries) +
                                        " other pages with its own canvas in place of the page shown (" + std::to_string(switched) + " do)");
    bound = ui::bind_level_canvases(renderer, doc, corpus, names, {}, meshes);
    if (level != "mpl_lobby_b2") return;

    // Measured (SCREENUI-3): the page actors carry no model, and the one placement in the level whose material
    // samples their texture is another screen's own surface, 29-31 m away. Their screens are added at runtime.
    check(bound.kiosk_targets.empty() && bound.kiosk_unmatched + bound.kiosk_curved == no_target,
          "no lobby_b2 kiosk page is put on a surface that is not its own (" + std::to_string(bound.kiosk_targets.size()) + " placed)");
    std::size_t biggest_spot = 0, spot_rows = 0;
    for (const ui::KioskSpot& k : bound.kiosk_spots) {
        biggest_spot = std::max(biggest_spot, k.rows.size());
        spot_rows += k.rows.size();
        std::printf("        kiosk spot %.2f %.2f %.2f: %zu pages\n", k.at.x, k.at.y, k.at.z, k.rows.size());
    }
    std::printf("      %zu kiosk spots, %zu pages, biggest %zu\n", bound.kiosk_spots.size(), spot_rows, biggest_spot);
    check(spot_rows == bound.kiosk_unmatched + bound.kiosk_curved && biggest_spot >= 22,
          "every kiosk page is listed at its kiosk spot (the customization kiosk has 24 pages)");
    std::map<u32, std::pair<u32, u32>> listed;   // row -> (page, pages)
    for (const ui::ScreenEntry& e : catalog.level)
        if (e.row != ui::ScreenEntry::kNoRow && e.pages > 0) listed[e.row] = {e.page, e.pages};
    bool every_page = true;
    for (const ui::KioskSpot& k : bound.kiosk_spots)
        for (u32 j = 0; j < k.rows.size(); ++j) every_page = every_page && listed.contains(k.rows[j]) && listed[k.rows[j]] == std::pair<u32, u32>{j + 1, static_cast<u32>(k.rows.size())};
    check(every_page, "the catalog lists each kiosk page as page k of N, so every page can be opened");

    // Full frames of the kiosk spots, looking from the room's middle side.
    u32 shots = 0;
    for (u32 i = 0; i < bound.kiosk_spots.size(); ++i) {
        const Vec3 at = bound.kiosk_spots[i].at;
        const f32  len = std::max(0.01f, std::sqrt(at.x * at.x + at.z * at.z));
        render::FlyCamera view;
        view.eye = {at.x - at.x / len * 2.5f, at.y + 0.4f, at.z - at.z / len * 2.5f};
        view.look_at(at);
        for (u32 f = 0; f < 60 && (f < 3 || raster->work_queued()); ++f) (void)renderer.capture(view, 320, 180);
        Result<render::CapturedFrame> frame = renderer.capture(view, 1280, 720, render::CaptureOptions{true, true});
        if (frame.ok() && !out_dir.empty()) shots += ui::write_png_file(out_dir / ("kiosk_" + level + "_spot" + std::to_string(i + 1) + ".png"), frame.value()).ok();
    }
    std::printf("      %u kiosk spot shots written\n", shots);

    // KIOSK_ATTACH §4: a page actor with a CR15PointerMeshCR shows its canvas on that strip at its own transform.
    std::printf("      %zu CR15PointerMeshCR rows, %u kiosk pages drawn on their strip\n", meshes.size(), bound.kiosk_curved);
    check(bound.kiosk_curved >= 46, "the kiosk pages with a CR15PointerMeshCR (46 measured) are drawn on their strips (" + std::to_string(bound.kiosk_curved) + ")");
    const auto draw_of = [&](u32 row) {
        const auto d = std::find(bound.draw_row.begin(), bound.draw_row.end(), row);
        return static_cast<u32>(d - bound.draw_row.begin());
    };
    u32 curved_spots = 0, page_one = 0;
    const ui::KioskSpot* biggest = nullptr;
    for (const ui::KioskSpot& k : bound.kiosk_spots) {
        if (!k.curved) continue;
        ++curved_spots;
        u32 with_curve = 0;
        for (const u32 r : k.rows) with_curve += bound.set->draws[draw_of(r)].curve ? 1 : 0;
        page_one += with_curve == 1 && bound.set->draws[draw_of(k.rows.front())].curve ? 1 : 0;
        if (biggest == nullptr || k.rows.size() > biggest->rows.size()) biggest = &k;
    }
    check(curved_spots > 0 && page_one == curved_spots,
          "each kiosk spot draws one strip, its page 1 (" + std::to_string(page_one) + " of " + std::to_string(curved_spots) + " spots)");
    if (biggest != nullptr && biggest->rows.size() > 1) {
        const u32 last = biggest->rows.back();
        const ui::LevelCanvases last_shown = ui::bind_level_canvases(renderer, doc, corpus, names, {bound.draw_pick[draw_of(last)]}, meshes);
        u32 with_curve = 0;
        for (const u32 r : biggest->rows) with_curve += last_shown.set->draws[draw_of(r)].curve ? 1 : 0;
        check(with_curve == 1 && last_shown.set->draws[draw_of(last)].curve, "picking the kiosk's last page draws that page's strip instead of page 1");
        bound = ui::bind_level_canvases(renderer, doc, corpus, names, {}, meshes);
    }
    // With the level's page components the strips are one kiosk that shows one page; every page can be picked.
    {
        const std::vector<ui::KioskPageRow> pages = ui::kiosk_pages(doc);
        const auto strips_match = [&](const ui::LevelCanvases& with, const ui::KioskSpot& k, u32 page) {
            std::set<u32> drawn;
            for (const std::vector<u32>& each : k.page_rows)
                for (const u32 r : each)
                    if (with.set->draws[draw_of(r)].curve) drawn.insert(r);
            return drawn == std::set<u32>(k.page_rows[page].begin(), k.page_rows[page].end());
        };
        const auto kiosk_of = [](const ui::LevelCanvases& with) {
            return std::max_element(with.kiosk_spots.begin(), with.kiosk_spots.end(), [](const auto& a, const auto& b) { return a.rows.size() < b.rows.size(); });
        };
        const ui::LevelCanvases paged = ui::bind_level_canvases(renderer, doc, corpus, names, {}, meshes, pages);
        const auto              kiosk = kiosk_of(paged);
        const auto curved = std::count_if(paged.kiosk_spots.begin(), paged.kiosk_spots.end(), [](const ui::KioskSpot& k) { return k.curved; });
        // One strip actor is on no page, so it keeps a spot of its own.
        check(pages.size() == 57 && curved == 2, "the 57 page components join the strips into one kiosk (" + std::to_string(curved - 1) + ")");
        check(kiosk->shown == kiosk->stock && strips_match(paged, *kiosk, kiosk->shown), "the kiosk draws the screens of one page only");
        u32 pickable = 0;
        for (u32 j = 0; j < kiosk->picks.size(); ++j) {
            const ui::LevelCanvases with = ui::bind_level_canvases(renderer, doc, corpus, names, {kiosk->picks[j]}, meshes, pages);
            pickable += kiosk_of(with)->shown == j && strips_match(with, *kiosk_of(with), j) ? 1 : 0;
        }
        check(pickable == kiosk->picks.size(), "each of the kiosk's " + std::to_string(kiosk->picks.size()) + " pages can be picked (" + std::to_string(pickable) + ")");
        bound = ui::bind_level_canvases(renderer, doc, corpus, names, {}, meshes);
    }
    kiosk_text_edit(level);

    // The cst kiosk's pages hang under root #356 (0x45084B8C7613E8B4) at the kiosk's standing area; the strips wrap
    // around it, concave and readable toward it (KIOSK_ATTACH §4: +z faces the standing area).
    const Vec3 standing{-22.4f, 0.7f, 13.5f};
    u32 near_strips = 0, facing = 0;
    for (const render::CanvasDraw& d : bound.set->draws) {
        if (!d.curve) continue;
        const std::vector<render::CanvasCurveSegment> segments = render::canvas_curve_segments(*d.curve, d.world);
        if (segments.empty()) continue;
        const render::Mat4& mid = segments[segments.size() / 2].uv_to_world;
        const Vec3 across{mid.m[0][0], mid.m[1][0], mid.m[2][0]};
        const Vec3 down{mid.m[0][1], mid.m[1][1], mid.m[2][1]};
        const Vec3 centre{mid.m[0][3] + 0.5f * (across.x + down.x), 0.f, mid.m[2][3] + 0.5f * (across.z + down.z)};
        const f32 dx = standing.x - centre.x, dz = standing.z - centre.z;
        if (dx * dx + dz * dz > 16.f) continue;
        ++near_strips;
        const Vec3 readable = render::vec3_cross(down, across);
        facing += readable.x * dx + readable.z * dz > 0.f ? 1 : 0;
    }
    check(near_strips >= 8 && facing == near_strips, "every kiosk strip within 4 m of the cst kiosk faces the kiosk's standing area (" +
                                                       std::to_string(facing) + " of " + std::to_string(near_strips) + ")");
    render::FlyCamera cst;
    cst.eye = {-22.4f, 1.6f, 13.5f};
    cst.look_at({-24.96f, 1.2f, 13.53f});
    for (u32 f = 0; f < 60 && (f < 3 || raster->work_queued()); ++f) (void)renderer.capture(cst, 320, 180);
    bind->reset_stats();
    Result<render::CapturedFrame> cst_frame = renderer.capture(cst, 1280, 720, render::CaptureOptions{true, true});
    check(bind->stats().curve_drawn >= curved_spots, "the bind draws every kiosk spot's strip (" + std::to_string(bind->stats().curve_drawn) + " of " +
                                                        std::to_string(curved_spots) + ")");
    if (cst_frame.ok() && !out_dir.empty())
        check(ui::write_png_file(out_dir / "kiosk_cst_page1.png", cst_frame.value()).ok(), "full-frame shot kiosk_cst_page1.png");

}

// S1-b: what a stock button does, and the script copy that makes a renamed copy of it do the same.
fs::path script_file(u64 asset) {
    char name[24];
    std::snprintf(name, sizeof name, "0x%016llX.bin", static_cast<unsigned long long>(asset));
    return test::corpus_dir() / "StreamingScriptWin10" / name;
}

// `container` with its DLL replaced by `dll`, reopened.
Result<echo::script::ScriptModule> reopen_with(std::vector<u8> container, const std::vector<u8>& dll) {
    if (container.size() < 20 + dll.size()) return echo::script::ScriptModule::open({}, "short");
    std::copy(dll.begin(), dll.end(), container.begin() + 20);
    return echo::script::ScriptModule::open(std::move(container), "reopened");
}

// A document whose one actor runs `assets`, one CScriptCR row each, built from `donor_row`.
echo::model::Document running(std::span<const u64> assets, const echo::model::ComponentInstance& donor_row, echo::FieldId asset_field) {
    echo::model::Document doc;
    doc.actors.emplace_back();
    for (u32 slot = 0; slot < assets.size(); ++slot) {
        echo::model::ComponentInstance row = donor_row;
        row.instance_name = echo::rad_hash("script_action_" + std::to_string(slot));
        for (auto& [id, value] : row.fields) {
            if (id == asset_field) value.v = assets[slot];
            if (id == echo::codecs::slot_field()) value.v = slot;
        }
        doc.actors.back().components.push_back(std::move(row));
    }
    return doc;
}

std::optional<echo::codecs::ButtonAction> stored_action(const echo::model::CanvasFieldEdit& e) {
    Result<echo::codecs::ButtonAction> a = echo::codecs::decode_button_action(e.value);
    if (!a.has_value()) return std::nullopt;
    return a.value();
}

// Redirect / Disable / Replace (kButtonActionPath edits): the record, what the export ships for each, undo and save.
void button_actions_run(const fs::path& out_dir, const std::vector<u8>& container, u64 kiosk_script, u64 kiosk_button,
                        std::span<const u64> pointer_scripts, const echo::model::ComponentInstance& donor_row) {
    namespace es = echo::script;
    namespace ec = echo::codecs;
    namespace em = echo::model;
    const echo::FieldId asset_field = *ec::record_field_id(es::script_component_system().value(), "scriptasset");
    const u64 button = kiosk_button;
    const auto action_edit = [&](const ec::ButtonAction& a) {
        return em::CanvasFieldEdit{kiosk_script, button, std::string(ec::kButtonActionPath), ec::encode_button_action(a), 0};
    };

    const ec::ButtonAction sample{ec::ButtonActionKind::Replace, 0x0123456789abcdefull, 0xfedcba9876543210ull};
    std::vector<u8> record = ec::encode_button_action(sample);
    const Result<ec::ButtonAction> read_back = ec::decode_button_action(record);
    std::vector<u8> bad_kind = record, short_record(record.begin(), record.end() - 1);
    bad_kind[0] = 4;
    const Result<ec::ButtonAction> refused_kind = ec::decode_button_action(bad_kind), refused_short = ec::decode_button_action(short_record);
    check(record.size() == 17 && read_back.has_value() && read_back.value() == sample && !refused_kind.has_value() &&
              !refused_short.has_value() && refused_kind.diagnostics().front().code == "CANVAS.ACTION.RECORD",
          "the action record round-trips; an unknown kind or a short record is refused CANVAS.ACTION.RECORD");

    // Disable: no copy ships, and the kiosk script ships muted under a map-scoped name, answering the button no more.
    {
        em::Document doc = running(std::array{kiosk_script}, donor_row, asset_field);
        doc.canvas_edits.push_back(action_edit({ec::ButtonActionKind::Disable, 0, 0}));
        std::vector<es::ShippedScript> shipped;
        Result<std::vector<es::ButtonCopyScript>> copies = es::apply_button_actions(doc, test::corpus_dir(), "screenui_actions", shipped);
        bool silent = copies.has_value() && copies.value().empty() && shipped.size() == 1 && shipped[0].source_asset == kiosk_script &&
                      shipped[0].asset != kiosk_script;
        if (silent) {
            Result<es::ScriptModule> m = reopen_with(container, shipped[0].dll);
            silent = m.has_value() && es::button_branches(m.value(), es::lift_flow_facts(m.value()), kiosk_button).empty();
        }
        check(silent, "Disable ships the button's script under a new name with every branch of the button muted, and no copy");
    }

    // Redirect: a script that sends an event, pointed at another one. Its copy answers the button and sends the new
    // event, never the old; the stock script ships muted.
    {
        u64 source = 0, element = 0, from = 0;
        std::vector<u8> source_container;
        for (const u64 asset : pointer_scripts) {
            std::vector<u8> bytes = read_file(script_file(asset));
            Result<es::ScriptModule> m = es::ScriptModule::open(bytes, "redirect");
            if (!m.has_value()) continue;
            const std::vector<u64> events = es::button_sent_events(m.value());
            const es::FlowFacts flow = es::lift_flow_facts(m.value());
            for (const es::FlowListener& l : flow.listeners) {
                if (l.gate != "shouldexecute" || events.empty() || element != 0) continue;
                for (const u64 name : es::gate_element_names(m.value(), l.gate_node.value_or(l.node)))
                    if (element == 0 && !es::button_branches(m.value(), flow, name).empty() && es::button_script_copy(m.value(), name, name).has_value())
                        element = name;
            }
            if (element == 0) continue;
            source = asset, from = events.front(), source_container = std::move(bytes);
            break;
        }
        const u64 to = static_cast<u64>(echo::rad_hash("screenui_redirected"));
        std::printf("      redirect: script %016llx, element %016llx, event %016llx -> %016llx\n", static_cast<unsigned long long>(source),
                    static_cast<unsigned long long>(element), static_cast<unsigned long long>(from), static_cast<unsigned long long>(to));
        em::Document doc = running(std::array{source}, donor_row, asset_field);
        doc.canvas_edits.push_back({source, element, std::string(ec::kButtonActionPath),
                                    ec::encode_button_action({ec::ButtonActionKind::Redirect, from, to}), 0});
        std::vector<es::ShippedScript> shipped;
        Result<std::vector<es::ButtonCopyScript>> copies = es::apply_button_actions(doc, test::corpus_dir(), "screenui_actions", shipped);
        bool redirected = source != 0 && copies.has_value() && !copies.value().empty();
        for (std::size_t i = 0; redirected && i < copies.value().size(); ++i) {
            const es::ButtonCopyScript& c = copies.value()[i];
            Result<es::ScriptModule> m = reopen_with(read_file(script_file(c.source_asset)), c.dll);
            if (!m.has_value()) redirected = false;
            if (!redirected) break;
            const std::vector<u64> sent = es::button_sent_events(m.value());
            redirected = c.element == element && !es::button_branches(m.value(), es::lift_flow_facts(m.value()), element).empty() &&
                         std::ranges::find(sent, to) != sent.end() && std::ranges::find(sent, from) == sent.end();
        }
        if (!copies.has_value()) std::printf("      redirect refused: %s\n", copies.diagnostics().front().message.c_str());
        bool muted = shipped.size() == 1 && shipped[0].source_asset == source;
        if (muted) {
            Result<es::ScriptModule> m = reopen_with(source_container, shipped[0].dll);
            muted = m.has_value() && es::button_branches(m.value(), es::lift_flow_facts(m.value()), element).empty();
        }
        check(redirected && muted, "Redirect ships a copy answering the button that sends the new event, not the old, and mutes the stock branches");
    }

    // Replace: the kiosk button takes the action of an element another script answers. That script ships unchanged,
    // so its element keeps working; the kiosk script ships with its button muted.
    {
        u64 other_script = 0, taken = 0;
        for (const u64 asset : pointer_scripts) {
            Result<es::ScriptModule> other = es::ScriptModule::open(read_file(script_file(asset)), "replace");
            if (asset == kiosk_script || taken != 0 || !other.has_value()) continue;
            other_script = asset;
            const es::FlowFacts flow = es::lift_flow_facts(other.value());
            for (const es::FlowListener& l : flow.listeners) {
                if (l.gate != "shouldexecute" || taken != 0) continue;
                for (const u64 name : es::gate_element_names(other.value(), l.gate_node.value_or(l.node)))
                    if (taken == 0 && name != kiosk_button && !es::button_branches(other.value(), flow, name).empty() &&
                        es::button_script_copy(other.value(), name, kiosk_button).has_value())
                        taken = name;
            }
        }
        std::printf("      replace: takes %016llx from script %016llx\n", static_cast<unsigned long long>(taken),
                    static_cast<unsigned long long>(other_script));
        em::Document doc = running(std::array{kiosk_script, other_script}, donor_row, asset_field);
        doc.canvas_edits.push_back(action_edit({ec::ButtonActionKind::Replace, taken, 0}));
        std::vector<es::ShippedScript> shipped;
        Result<std::vector<es::ButtonCopyScript>> copies = es::apply_button_actions(doc, test::corpus_dir(), "screenui_actions", shipped);
        if (!copies.has_value()) std::printf("      replace refused: %s\n", copies.diagnostics().front().message.c_str());
        bool replaced = taken != 0 && copies.has_value() && copies.value().size() == 1 && copies.value()[0].source_asset == other_script &&
                        copies.value()[0].element == kiosk_button;
        if (replaced) {
            Result<es::ScriptModule> m = reopen_with(read_file(script_file(other_script)), copies.value()[0].dll);
            replaced = m.has_value() && !es::button_branches(m.value(), es::lift_flow_facts(m.value()), kiosk_button).empty() &&
                       es::button_branches(m.value(), es::lift_flow_facts(m.value()), taken).empty();
        }
        const bool other_untouched = std::none_of(shipped.begin(), shipped.end(), [&](const es::ShippedScript& s) { return s.source_asset == other_script; });
        const bool kiosk_muted = std::any_of(shipped.begin(), shipped.end(), [&](const es::ShippedScript& s) { return s.source_asset == kiosk_script; });
        check(replaced && other_untouched && kiosk_muted,
              "Replace ships a copy of the other element's script answering the button alone; that script ships unchanged, the button's own muted");
        doc.canvas_edits.back() = action_edit({ec::ButtonActionKind::Replace, 0x0badc0de0badc0deull, 0});
        shipped.clear();
        Result<std::vector<es::ButtonCopyScript>> nothing = es::apply_button_actions(doc, test::corpus_dir(), "screenui_actions", shipped);
        check(!nothing.has_value() && nothing.diagnostics().front().code == "SCR.BUTTON.REPLACE",
              "Replace with an element no script answers is refused SCR.BUTTON.REPLACE");
    }

    // Scope: a shared action reaches every screen showing the canvas; "Make unique" gives one screen's copy its own
    // name for the button, so its action leaves the stock script, and so the other screen, alone.
    {
        constexpr u64 kCanvas = 0xEE7456AC8D806B1Bull;         // lobby_b2's kiosk canvas
        constexpr u64 kCanvasButton = 0x2f0b8e0ef26293e0ull;   // a button on it
        constexpr echo::FieldId kUiAsset{21};
        em::Document doc = running(std::array{kiosk_script}, donor_row, asset_field);
        for (u32 n = 1; n <= 2; ++n) {
            em::Actor& a = doc.actors.emplace_back();
            a.id = static_cast<echo::ActorId>(100 + n);
            a.name = "screen_" + std::to_string(n);
            a.nodeid = static_cast<echo::ActorNameHash>(static_cast<u64>(echo::rad_hash(a.name)));
            em::ComponentInstance row;
            row.system = ec::system_of_type("CCanvasUICRWin10");
            row.instance_name = echo::rad_hash("canvas");
            row.fields = {{kUiAsset, em::FieldValue{echo::registry::ValueKind::U64, kCanvas}}};
            a.components.push_back(row);
        }
        em::Actor& here = doc.actors[1];
        const bool shown = persist::actor_shown_canvas(here) == kCanvas && persist::actor_shown_canvas(doc.actors[2]) == kCanvas;
        const std::size_t shared_screens = persist::screens_sharing_element(doc, kCanvas, button);
        const std::optional<u64> unique = persist::actor_unique_element_name(doc, here.id, button);
        const u64 copy = persist::actor_canvas_copy(here, kCanvas);
        // What Make unique leaves: this screen shows its own copy, which renames the button.
        here.components[0].fields[0].second = em::FieldValue{echo::registry::ValueKind::U64, copy};
        doc.canvas_edits.push_back({copy, button, std::string(ec::kUniqueButtonPath), ec::encode_unique_name(unique.value_or(0)), kCanvas});
        const auto sort_edits = [&] {
            std::stable_sort(doc.canvas_edits.begin(), doc.canvas_edits.end(), [](const auto& a, const auto& b) { return a.asset < b.asset; });
        };
        sort_edits();
        const std::size_t unique_screens = persist::screens_sharing_element(doc, kCanvas, button);
        std::printf("      scope: %zu screens share the button, %zu after Make unique\n",shared_screens, unique_screens);
        check(shown && shared_screens == 2 && unique && *unique != kiosk_button && unique_screens == 1 && em::canvas_source(doc, copy) == kCanvas,
              "a shared action reaches both screens showing the canvas; after Make unique on one, only the other");

        Result<std::vector<es::ButtonCopyScript>> same = es::button_copy_scripts(doc, test::corpus_dir(), "screenui_actions", {});
        bool answers = unique && same.has_value() && same.value().size() == 1 && same.value()[0].element == *unique &&
                       same.value()[0].donor == kiosk_button && same.value()[0].source_asset == kiosk_script;
        if (answers) {
            Result<es::ScriptModule> m = reopen_with(container, same.value()[0].dll);
            answers = m.has_value() && !es::button_branches(m.value(), es::lift_flow_facts(m.value()), *unique).empty() &&
                      es::button_branches(m.value(), es::lift_flow_facts(m.value()), kiosk_button).empty();
        }
        check(answers, "a button made unique ships a copy of its script answering its new name alone, so its press does what it did");

        doc.canvas_edits.push_back({copy, button, std::string(ec::kButtonActionPath), ec::encode_button_action({ec::ButtonActionKind::Disable, 0, 0}), kCanvas});
        sort_edits();
        std::vector<es::ShippedScript> shipped;
        Result<std::vector<es::ButtonCopyScript>> copies = es::apply_button_actions(doc, test::corpus_dir(), "screenui_actions", shipped);
        Result<std::vector<es::ButtonCopyScript>> same_after = es::button_copy_scripts(doc, test::corpus_dir(), "screenui_actions", {});
        check(copies.has_value() && copies.value().empty() && shipped.empty() && same_after.has_value() && same_after.value().empty(),
              "Disable on a screen made unique ships nothing for it and leaves the stock script, so the other screen's button still works");

        const std::vector<u8> stock = read_file(test::corpus_dir() / "CUICanvasResourceWin10" / "0xEE7456AC8D806B1B.bin");
        const std::vector<em::CanvasFieldEdit> rename = {
            {copy, kCanvasButton, std::string(ec::kUniqueButtonPath), ec::encode_unique_name(unique.value_or(1)), kCanvas}};
        Result<std::vector<u8>> renamed = ec::apply_unique_names(stock, rename);
        Result<ec::UiCanvas> before = ec::decode_ui_canvas(stock);
        bool one_renamed = renamed.has_value() && before.has_value();
        if (one_renamed) {
            Result<ec::UiCanvas> after = ec::decode_ui_canvas(renamed.value());
            std::size_t changed = 0;
            one_renamed = after.has_value() && after.value().prims.size() == before.value().prims.size();
            for (std::size_t i = 0; one_renamed && i < after.value().prims.size(); ++i) {
                const u64 was = before.value().prims[i].name, now = after.value().prims[i].name;
                if (was != now) ++changed, one_renamed = was == kCanvasButton && now == unique.value_or(1);
            }
            one_renamed = one_renamed && changed == 1 && after.value().behaviours.size() == before.value().behaviours.size();
        }
        std::vector<em::CanvasFieldEdit> missing = rename;
        missing[0].element = 0x00000000deadbeefull;
        Result<std::vector<u8>> refused = ec::apply_unique_names(stock, missing);
        check(one_renamed && !refused.has_value() && refused.diagnostics().front().code == "CANVAS.UNIQUE.ELEMENT",
              "the export renames the unique button in that screen's canvas alone, and refuses an element the canvas lacks");
    }

    // Undo: each action is one step, and undoing it leaves no action edit.
    {
        em::Document doc = running(std::array{kiosk_script}, donor_row, asset_field);
        em::CommandStack stack(doc);
        bool undone = true;
        for (const ec::ButtonAction& a : {ec::ButtonAction{ec::ButtonActionKind::Disable, 0, 0},
                                          ec::ButtonAction{ec::ButtonActionKind::Redirect, 1, 2},
                                          ec::ButtonAction{ec::ButtonActionKind::Replace, 3, 0}}) {
            Result<persist::AuthoredCommand> cmd = persist::author_set_canvas_edit(doc, action_edit(a), "Button action");
            if (!cmd.has_value()) {
                std::printf("      action refused: %s\n", cmd.diagnostics().front().message.c_str());
                undone = false;
                break;
            }
            stack.apply(std::move(cmd.value().command));
            const em::CanvasFieldEdit* set = em::find_canvas_edit(doc, kiosk_script, button, ec::kButtonActionPath);
            const bool stored = set != nullptr && stored_action(*set) == a;
            const bool popped = stack.undo();
            undone = undone && stored && popped && em::find_canvas_edit(doc, kiosk_script, button, ec::kButtonActionPath) == nullptr;
        }
        check(undone, "Disable, Redirect and Replace each store their record and undo to no action");
    }

    // Save: the action survives a project save and load.
    {
        em::Document doc = running(std::array{kiosk_script}, donor_row, asset_field);
        const ec::ButtonAction redirect{ec::ButtonActionKind::Redirect, 0x1111222233334444ull, 0x5555666677778888ull};
        doc.canvas_edits.push_back(action_edit(redirect));
        fs::create_directories(out_dir);
        if (!persist::level_roster_installed()) {
            Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv");
            if (roster.has_value()) persist::install_level_roster(std::move(roster.value()));
        }
        const fs::path project = out_dir / "button_actions.emk2";
        const Status saved = persist::save(doc, persist::ProjectSettings{"mpl_lobby_b2", "r14_glb_global_mp"}, {}, em::CarriedSet{}, {}, project);
        if (!saved.ok()) std::printf("      save refused: %s\n", saved.diagnostics().front().message.c_str());
        Result<persist::LoadedProject> loaded = persist::load(project);
        if (saved.ok() && !loaded.has_value()) std::printf("      load refused: %s\n", loaded.diagnostics().front().message.c_str());
        const em::CanvasFieldEdit* kept =
            saved.ok() && loaded.has_value() ? em::find_canvas_edit(loaded.value().doc, kiosk_script, button, ec::kButtonActionPath) : nullptr;
        check(kept != nullptr && stored_action(*kept) == redirect,
              "a Redirect saved in a project loads back unchanged");
    }
}

// An added button's panel action and Make unique act on its copy: no stock script answers it, so apply_button_actions
// leaves it alone and button_copy_scripts ships no copy (Disable), a renamed copy (Redirect) or one under the new name.
void added_button_actions(const echo::model::Document& base, const std::vector<u8>& container, const fs::path& corpus,
                          const echo::script::ButtonCopyScript& plain) {
    namespace es = echo::script;
    namespace ec = echo::codecs;
    namespace em = echo::model;
    const em::CanvasFieldEdit added = base.canvas_edits.back();
    const auto open_copy = [&](const std::vector<u8>& dll) {
        std::vector<u8> c = container;
        std::copy(dll.begin(), dll.end(), c.begin() + 20);
        return es::ScriptModule::open(std::move(c), "added button copy");
    };
    const auto with = [&](std::string_view path, std::vector<u8> value) {
        em::Document doc = base;
        doc.canvas_edits.push_back({added.asset, added.element, std::string(path), std::move(value), 0});
        return doc;
    };
    {
        const em::Document doc = with(ec::kButtonActionPath, ec::encode_button_action({ec::ButtonActionKind::Disable, 0, 0}));
        std::vector<es::ShippedScript> shipped;
        Result<std::vector<es::ButtonCopyScript>> copies = es::button_copy_scripts(doc, corpus, "screenui_buttons", {});
        Result<std::vector<es::ButtonCopyScript>> actions = es::apply_button_actions(doc, corpus, "screenui_buttons", shipped);
        check(copies.has_value() && copies.value().empty() && actions.has_value() && actions.value().empty() && shipped.empty(),
              "a Disabled added button ships no copy and mutes no stock script");
    }
    {
        Result<es::ScriptModule> plain_module = open_copy(plain.dll);
        const std::vector<u64> sent = plain_module.has_value() ? es::button_sent_events(plain_module.value()) : std::vector<u64>{};
        const u64 to = static_cast<u64>(echo::rad_hash("screenui_copy_redirected"));
        std::printf("      added-button redirect: the copy sends %zu event(s)\n", sent.size());
        bool redirected = !sent.empty();
        if (redirected) {
            const em::Document doc =
                with(ec::kButtonActionPath, ec::encode_button_action({ec::ButtonActionKind::Redirect, sent.front(), to}));
            Result<std::vector<es::ButtonCopyScript>> copies = es::button_copy_scripts(doc, corpus, "screenui_buttons", {});
            redirected = copies.has_value() && copies.value().size() == 1 && copies.value().front().element == plain.element;
            if (!copies.has_value()) std::printf("      added-button redirect refused: %s\n", copies.diagnostics().front().message.c_str());
            if (redirected) {
                Result<es::ScriptModule> m = open_copy(copies.value().front().dll);
                const std::vector<u64> now = m.has_value() ? es::button_sent_events(m.value()) : std::vector<u64>{};
                redirected = m.has_value() && std::ranges::find(now, to) != now.end() && std::ranges::find(now, sent.front()) == now.end() &&
                             !es::button_branches(m.value(), es::lift_flow_facts(m.value()), plain.element).empty();
            }
        }
        check(redirected, "a Redirected added button ships one copy that sends the new event, not the old");
    }
    {
        const u64 unique = static_cast<u64>(echo::rad_hash("screenui_copy_unique"));
        const em::Document doc = with(ec::kUniqueButtonPath, ec::encode_unique_name(unique));
        Result<std::vector<es::ButtonCopyScript>> copies = es::button_copy_scripts(doc, corpus, "screenui_buttons", {});
        bool renamed = copies.has_value() && copies.value().size() == 1 && copies.value().front().element == unique &&
                       copies.value().front().asset != plain.asset;
        if (renamed) {
            Result<es::ScriptModule> m = open_copy(copies.value().front().dll);
            renamed = m.has_value() && !es::button_branches(m.value(), es::lift_flow_facts(m.value()), unique).empty() &&
                      es::button_branches(m.value(), es::lift_flow_facts(m.value()), plain.element).empty();
        }
        check(renamed, "an added button made unique ships its copy answering the unique name alone");
    }
}

// A button added to a screen whose object has no pointer interface: the game fails such a level (L29), so the add
// is refused when authored and an older project's is refused at export. A text add stays allowed.
void button_needs_pointer_interface(const echo::codecs::CanvasElementAdd& button_add, u64 canvas) {
    namespace ec = echo::codecs;
    namespace em = echo::model;
    namespace ep = echo::persist;
    const echo::CsNameHash canvas_system = ec::system_of_type("CCanvasUICRWin10");
    const echo::CsNameHash pointer_system = ec::system_of_type("CR15PointerInterfaceCRWin10");
    if (!check(canvas_system != echo::CsNameHash{} && pointer_system != echo::CsNameHash{},
               "the registry names the canvas and pointer interface tables"))
        return;
    em::Document doc;
    em::Actor& screen = doc.actors.emplace_back();
    screen.id = echo::ActorId{7};
    screen.name = "screenui_nameplate";
    screen.nodeid = static_cast<echo::ActorNameHash>(echo::rad_hash(screen.name));
    em::ComponentInstance shows;
    shows.system = canvas_system;
    shows.instance_name = echo::rad_hash("screenui_canvas");
    shows.fields = {{echo::FieldId{21}, em::FieldValue{echo::registry::ValueKind::U64, canvas}}};
    screen.components.push_back(shows);
    ec::CanvasElementAdd text_add = button_add;
    text_add.button = false;
    const u64 element = static_cast<u64>(echo::rad_hash("button_copy_1"));
    const auto author = [&](const em::Document& d, const ec::CanvasElementAdd& add) {
        return ep::author_actor_canvas_edits(d, screen.id, {{element, std::string(ec::kCanvasAddPath), ec::encode_element_add(add)}}, "add");
    };
    Result<ep::AuthoredCommand> refused = author(doc, button_add);
    Result<ep::AuthoredCommand> text = author(doc, text_add);
    std::printf("      no pointer interface: button add %s; text add %s\n",
                refused.has_value() ? "accepted" : refused.diagnostics().front().code.c_str(), text.has_value() ? "accepted" : "refused");
    check(!refused.has_value() && refused.diagnostics().front().code == "PRJ.CANVAS_EDIT.NOT_PRESSABLE" && text.has_value(),
          "a button added to a screen whose object has no pointer interface is refused when authored; a text add is not");

    em::Document older = doc;
    older.canvas_edits.push_back({canvas, element, std::string(ec::kCanvasAddPath), ec::encode_element_add(button_add), 0});
    em::Document text_only = doc;
    text_only.canvas_edits.push_back({canvas, element, std::string(ec::kCanvasAddPath), ec::encode_element_add(text_add), 0});
    check(ec::unpressable_button_screen(older) == &older.actors.front() && ec::unpressable_button_screen(text_only) == nullptr,
          "the export check names the screen an older project added a button to, and passes a text add");

    em::ComponentInstance pointer;
    pointer.system = pointer_system;
    pointer.instance_name = echo::rad_hash("screenui_pointer");
    for (em::Document* d : {&doc, &older}) d->actors.front().components.push_back(pointer);
    Result<ep::AuthoredCommand> pressable = author(doc, button_add);
    check(pressable.has_value() && ec::unpressable_button_screen(older) == nullptr,
          "with a pointer interface on the object the same button add is authored and exports");
}

void buttons_run(const fs::path& out_dir) {
    namespace es = echo::script;
    const fs::path corpus = test::corpus_dir();
    constexpr u64 kSmallest = 0x86300AC7254C2EB8ull;   // the smallest of the 8 pointer scripts
    constexpr u64 kDonor = 0xf57b35aa78607782ull;      // its one R15PointerInteractBehavior element
    constexpr u64 kCopy = 0x00c0ffee00c0ffeeull;
    const std::vector<u8> container = read_file(corpus / "StreamingScriptWin10" / "0x86300AC7254C2EB8.bin");
    Result<es::ScriptModule> stock = es::ScriptModule::open(container, "86300ac7254c2eb8");
    check(stock.has_value(), "the smallest pointer script opens");
    if (!stock.has_value()) return;
    const std::vector<es::ButtonBranch> donor = es::button_branches(stock.value(), es::lift_flow_facts(stock.value()), kDonor);
    std::set<u64> states, gates;
    for (const es::ButtonBranch& b : donor) states.insert(b.state), gates.insert(b.gate);
    check(donor.size() == 3 && gates == std::set<u64>{0xd53ea774ull} &&
              states == std::set<u64>{es::kButtonIdle, es::kButtonHover, es::kButtonClicked},
          "the button's idle, hover and clicked listeners all sit behind gate d53ea774");

    const std::vector<u64> pointer_scripts = {0x0E31D1F1AB28F84Aull, 0x13199E5508FCE340ull, 0x24CDFD9F52395954ull, kSmallest,
                                              0xACCDE4944E61E68Full, 0xC10649F0DEDF60F8ull, 0xC59C1438357D9B9Cull, 0xF762837DB44BC4EAull};
    std::size_t listeners = 0, named = 0;
    for (const u64 asset : pointer_scripts) {
        char name[24];
        std::snprintf(name, sizeof name, "0x%016llX.bin", static_cast<unsigned long long>(asset));
        Result<es::ScriptModule> m = es::ScriptModule::open(read_file(corpus / "StreamingScriptWin10" / name), "x");
        if (!m.has_value()) continue;
        for (const es::FlowListener& l : es::lift_flow_facts(m.value()).listeners) {
            if (es::button_state_name(l.event).empty()) continue;
            ++listeners;
            named += l.gate == "shouldexecute" && !es::gate_element_names(m.value(), l.gate_node.value_or(l.node)).empty();
        }
    }
    std::printf("      %zu button-state listeners in the 8 pointer scripts, %zu gated by an element name\n", listeners, named);
    check(listeners == 53 && named == listeners, "every button-state listener of the 8 pointer scripts is gated by an element name (53)");

    Result<std::vector<es::ButtonBranch>> found = es::stock_button_branches(corpus, pointer_scripts, kDonor);
    check(found.has_value() && found.value().size() == 3 && found.value().front().asset == kSmallest,
          "the corpus search finds the donor's branches in its own script only");

    const std::span<const u8> dll = stock.value().dll();
    Result<std::vector<u8>> copy = es::retarget_button_element(std::vector<u8>(dll.begin(), dll.end()), kDonor, kCopy);
    check(copy.has_value(), "the donor's script copies onto a new element name");
    if (!copy.has_value()) return;
    std::size_t changed = 0;
    for (std::size_t i = 0; i < dll.size(); ++i) changed += dll[i] != copy.value()[i];
    std::vector<u8> copied_container = container;
    std::copy(copy.value().begin(), copy.value().end(), copied_container.begin() + 20);   // the DLL follows the 20-byte container header
    Result<es::ScriptModule> reopened = es::ScriptModule::open(std::move(copied_container), "copy");
    check(reopened.has_value(), "the copy opens as a script");
    if (!reopened.has_value()) return;
    const es::FlowFacts copy_flow = es::lift_flow_facts(reopened.value());
    const std::size_t answers_copy = es::button_branches(reopened.value(), copy_flow, kCopy).size();
    const std::size_t answers_donor = es::button_branches(reopened.value(), copy_flow, kDonor).size();
    std::printf("      copy: %zu bytes changed, %zu branches answer the copy, %zu the donor\n", changed, answers_copy, answers_donor);
    check(answers_copy == 3 && answers_donor == 0 && changed <= 3 * 8,
          "the copy answers the new name with the donor's three branches and no longer answers the donor");
    Result<std::vector<u8>> absent = es::retarget_button_element(std::vector<u8>(dll.begin(), dll.end()), kCopy, kDonor);
    check(!absent.has_value() && absent.diagnostics().front().code == "SCR.BUTTON.NO_NAME", "a name the script never loads is refused");

    namespace ec = echo::codecs;
    Result<ec::UiCanvas> canvas = ec::decode_ui_canvas(read_file(corpus / "CUICanvasResourceWin10" / "0x86300AC7254C2EB8.bin"));
    check(canvas.has_value() && canvas.value().prims.size() > 5, "the smallest pointer script's canvas decodes");
    if (!canvas.has_value() || canvas.value().prims.size() <= 5) return;
    const ec::UiCanvas& screen = canvas.value();
    ec::CanvasElementAdd add;
    add.kind = screen.prims[0].type;
    add.donor_canvas = kSmallest;
    add.donor_prim = 0;
    add.rect = {10.f, 10.f, 110.f, 60.f};
    add.button = true;
    ec::CanvasElementAdd plain = add;
    plain.button = false;
    Result<ec::CanvasElementAdd> round = ec::decode_element_add(ec::encode_element_add(add));
    Result<ec::CanvasElementAdd> round_plain = ec::decode_element_add(ec::encode_element_add(plain));
    check(round.has_value() && round.value() == add && round_plain.has_value() && !round_plain.value().button,
          "a button copy's add record round-trips with its flag, and an older record reads as a plain add");
    Result<ec::UiCanvas> grown = ec::add_canvas_element(screen, kCopy, add, screen);
    std::size_t driving_copy = 0;
    if (grown.has_value())
        for (const ec::UiBehaviour& b : grown.value().behaviours) driving_copy += b.prim == screen.prims.size();
    check(grown.has_value() && driving_copy == 2 && grown.value().behaviours.size() == screen.behaviours.size() + 2,
          "the copied button takes the donor's two pointer behaviours, driving the new prim");
    ec::CanvasElementAdd text_add = add;
    text_add.kind = screen.prims[5].type;
    text_add.donor_prim = 5;
    Result<ec::UiCanvas> not_button = ec::add_canvas_element(screen, kCopy, text_add, screen);
    check(!not_button.has_value() && not_button.diagnostics().front().code == "CANVAS.ADD.NOT_BUTTON",
          "an element the pointer does not press is refused as a button copy");

    Result<es::ButtonScriptCopy> script_copy = es::button_script_copy(stock.value(), kDonor, kCopy);
    check(script_copy.has_value(), "the donor's script copies as a button script");
    if (!script_copy.has_value()) return;
    std::vector<u8> copy_container = container;
    std::copy(script_copy.value().dll.begin(), script_copy.value().dll.end(), copy_container.begin() + 20);
    Result<es::ScriptModule> copy_module = es::ScriptModule::open(std::move(copy_container), "button copy");
    check(copy_module.has_value(), "the button script copy opens");
    if (!copy_module.has_value()) return;
    const es::FlowFacts button_flow = es::lift_flow_facts(copy_module.value());
    std::size_t foreign = 0;
    for (const es::FlowListener& l : button_flow.listeners) {
        if (l.gate != "shouldexecute") continue;
        for (const u64 name : es::gate_element_names(copy_module.value(), l.gate_node.value_or(l.node)))
            foreign += name != kCopy && name != es::kMutedButton;
    }
    std::printf("      button script copy: %zu gate names muted, %zu ungated listeners, %zu foreign gate names left\n",
                script_copy.value().muted, script_copy.value().ungated_events.size(), foreign);
    check(es::button_branches(copy_module.value(), button_flow, kCopy).size() == 3 && foreign == 0,
          "the button script copy answers the copy with the donor's three branches and no gate answers another element");

    // 86300's one ungated listener (OnPageElementDisabled): if this instance's tip flag is set, clear it and clear the
    // tooltip. The flag is the instance's own, so a copy clears only a tip it showed.
    constexpr u64 kPageElementDisabled = 0xE06A2704D47EA01Cull;
    es::LiftFacts stock_exits;
    stock_exits.asset = "86300ac7254c2eb8";
    const bool exits_lift = es::lift_next_node(stock.value(), stock_exits).has_value();
    const es::FlowFacts stock_flow = es::lift_flow_facts(stock.value());
    const auto disabled = std::find_if(stock_flow.listeners.begin(), stock_flow.listeners.end(),
                                       [&](const es::FlowListener& l) { return l.event == kPageElementDisabled; });
    std::string stock_effect = "no listener";
    std::string planted_effect = "no listener";
    if (exits_lift && disabled != stock_flow.listeners.end()) {
        stock_effect = es::ungated_listener_effect(stock_flow.nodes, stock_exits.exit_table, disabled->node);
        // The same walk with the flag write leading to the script's press sound instead of the tooltip clear.
        std::vector<es::LiftedExitEntry> planted = stock_exits.exit_table;
        for (es::LiftedExitEntry& e : planted) {
            if (e.from == 0xA24ED45Full) e.to = 0x348DC8B5ull;
        }
        planted_effect = es::ungated_listener_effect(stock_flow.nodes, planted, disabled->node);
    }
    std::printf("      ungated OnPageElementDisabled: stock effect '%s', planted effect '%s'\n", stock_effect.c_str(),
                planted_effect.c_str());
    check(stock_effect.empty() && script_copy.value().ungated_events == std::vector<u64>{kPageElementDisabled},
          "the copy keeps 86300's ungated listener: it only clears its own instance's tip");
    check(planted_effect == "WWISEEVENT2DNODE",
          "an ungated listener reaching a sound is found, so a copy would not play it a second time");
    // 86300 gates one element only; a pointer script gating several shows the other gates muted.
    std::size_t multi_muted = 0, multi_foreign = 0;
    u64 multi_asset = 0;
    for (const u64 asset : pointer_scripts) {
        char name[24];
        std::snprintf(name, sizeof name, "0x%016llX.bin", static_cast<unsigned long long>(asset));
        std::vector<u8> bytes = read_file(corpus / "StreamingScriptWin10" / name);
        Result<es::ScriptModule> m = es::ScriptModule::open(bytes, "multi");
        if (!m.has_value()) continue;
        std::set<u64> gated;
        for (const es::FlowListener& l : es::lift_flow_facts(m.value()).listeners) {
            if (l.gate != "shouldexecute") continue;
            for (const u64 g : es::gate_element_names(m.value(), l.gate_node.value_or(l.node))) gated.insert(g);
        }
        if (gated.size() < 2) continue;
        Result<es::ButtonScriptCopy> c = es::button_script_copy(m.value(), *gated.begin(), kCopy);
        if (!c.has_value()) {
            std::printf("      %016llx refuses: %s\n", static_cast<unsigned long long>(asset), c.diagnostics().front().message.c_str());
            continue;
        }
        std::copy(c.value().dll.begin(), c.value().dll.end(), bytes.begin() + 20);
        Result<es::ScriptModule> reopened_multi = es::ScriptModule::open(std::move(bytes), "multi copy");
        if (!reopened_multi.has_value()) continue;
        for (const es::FlowListener& l : es::lift_flow_facts(reopened_multi.value()).listeners) {
            if (l.gate != "shouldexecute") continue;
            for (const u64 g : es::gate_element_names(reopened_multi.value(), l.gate_node.value_or(l.node)))
                multi_foreign += g != kCopy && g != es::kMutedButton;
        }
        for (const es::RemovedEvent& r : c.value().removed_events)
            std::printf("      %016llx copy stops hearing %016llx (%s)\n", static_cast<unsigned long long>(asset),
                        static_cast<unsigned long long>(r.event), r.effect.c_str());
        multi_muted = c.value().muted;
        multi_asset = asset;
        break;
    }
    std::printf("      multi-element script %016llx: %zu gate names muted, %zu foreign left\n",
                static_cast<unsigned long long>(multi_asset), multi_muted, multi_foreign);
    check(multi_asset != 0 && multi_muted > 0 && multi_foreign == 0,
          "in a script gating several elements, the copy's gates answer the copy alone");
    // A copy whose donor script runs an effect from an ungated listener stops hearing that event; its branches stay.
    std::size_t removed_checked = 0, removed_still_heard = 0;
    for (const u64 asset : pointer_scripts) {
        char name[24];
        std::snprintf(name, sizeof name, "0x%016llX.bin", static_cast<unsigned long long>(asset));
        std::vector<u8> bytes = read_file(corpus / "StreamingScriptWin10" / name);
        Result<es::ScriptModule> m = es::ScriptModule::open(bytes, "removed");
        if (!m.has_value()) continue;
        const es::FlowFacts mf = es::lift_flow_facts(m.value());
        std::optional<u64> element;
        for (const es::FlowListener& l : mf.listeners) {
            if (l.gate != "shouldexecute" || element) continue;
            const std::vector<u64> names = es::gate_element_names(m.value(), l.gate_node.value_or(l.node));
            if (!names.empty()) element = names.front();
        }
        if (!element) continue;
        Result<es::ButtonScriptCopy> c = es::button_script_copy(m.value(), *element, kCopy);
        if (!c.has_value() || c.value().removed_events.empty()) continue;
        std::copy(c.value().dll.begin(), c.value().dll.end(), bytes.begin() + 20);
        Result<es::ScriptModule> reopened_removed = es::ScriptModule::open(std::move(bytes), "removed copy");
        if (!reopened_removed.has_value()) continue;
        const es::FlowFacts rf = es::lift_flow_facts(reopened_removed.value());
        for (const es::RemovedEvent& r : c.value().removed_events) {
            ++removed_checked;
            removed_still_heard += std::any_of(rf.listeners.begin(), rf.listeners.end(),
                                               [&](const es::FlowListener& l) { return l.event == r.event; });
        }
        if (es::button_branches(reopened_removed.value(), rf, kCopy).empty()) ++removed_still_heard;
    }
    std::printf("      ungated effects dropped from copies: %zu checked, %zu still heard\n", removed_checked, removed_still_heard);
    check(removed_checked > 0 && removed_still_heard == 0,
          "a copy stops hearing the events whose ungated listeners run an effect, and keeps its button branches");

    Result<echo::CsNameHash> system = es::script_component_system();
    const std::optional<echo::FieldId> asset_field =
        system.has_value() ? ec::record_field_id(system.value(), "scriptasset") : std::nullopt;
    check(asset_field.has_value(), "the CScriptCR table names its scriptasset field");
    if (!asset_field) return;
    echo::model::Document doc;
    doc.actors.emplace_back();
    echo::model::ComponentInstance row;
    row.system = system.value();
    row.instance_name = echo::rad_hash("script_kiosk");
    row.fields = {{*asset_field, echo::model::FieldValue{echo::registry::ValueKind::U64, kSmallest}},
                  {ec::slot_field(), echo::model::FieldValue{echo::registry::ValueKind::U32, u32{0}}}};
    std::sort(row.fields.begin(), row.fields.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    doc.actors.back().components.push_back(row);
    doc.canvas_edits.push_back({kSmallest, kCopy, std::string(ec::kCanvasAddPath), ec::encode_element_add(add), 0});
    Result<std::vector<es::ButtonCopyScript>> shipped = es::button_copy_scripts(doc, corpus, "screenui_buttons", {});
    bool answers = false;
    if (shipped.has_value() && shipped.value().size() == 1) {
        std::vector<u8> c = container;
        std::copy(shipped.value().front().dll.begin(), shipped.value().front().dll.end(), c.begin() + 20);
        Result<es::ScriptModule> m = es::ScriptModule::open(std::move(c), "shipped copy");
        answers = m.has_value() && es::button_branches(m.value(), es::lift_flow_facts(m.value()), kCopy).size() == 3 &&
                  shipped.value().front().source_asset == kSmallest && shipped.value().front().asset != kSmallest;
    }
    check(answers, "the export ships the copied script, wired to the copy's element name");
    if (!answers) return;
    const std::size_t rows = es::add_button_copy_rows(doc, shipped.value(), {}, [](u64) { return std::vector<u64>{}; });
    const std::vector<echo::model::ComponentInstance>& comps = doc.actors.back().components;
    bool wired = rows == 1 && comps.size() == 2 && comps[1].instance_name != comps[0].instance_name;
    if (wired) {
        for (const auto& [id, value] : comps[1].fields) {
            if (id == *asset_field) wired = wired && std::get<u64>(value.v) == shipped.value().front().asset;
            if (id == ec::slot_field()) wired = wired && std::get<u32>(value.v) == 1;
        }
    }
    check(wired, "a row beside the donor script's row runs the copy, in the next slot under its own instance name");
    added_button_actions(doc, container, corpus, shipped.value().front());
    button_needs_pointer_interface(add, kSmallest);
    button_actions_run(out_dir, container, kSmallest, kDonor, pointer_scripts, row);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // A hang must end as a failure, never as a run holding the machine's GPU lock.
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::minutes(10));
        std::printf("FAIL canvas_bind_tests did not finish within 10 minutes\n");
        std::_Exit(1);
    }).detach();
    fs::path    out_dir;
    std::string level = "mpl_arena_a";
    bool        screens = false;
    bool        buttons = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--mutant" && i + 1 < argc) g_mutant = argv[++i];
        if (arg == "--no-game-ui-env") {
            g_no_game_ui_env = true;
            _putenv_s("ECHO_NO_GAME_UI", "1");
        }
        else if (arg == "--out" && i + 1 < argc) out_dir = argv[++i];
        else if (arg == "--level" && i + 1 < argc) level = argv[++i];
        else if (arg == "--screens") screens = true;
        else if (arg == "--buttons") buttons = true;
    }
    if (g_mutant == "retarget-first-only") _putenv_s("ECHO_BUTTON_RETARGET_FIRST_ONLY", "1");
    if (g_mutant == "copy-missing") _putenv_s("ECHO_BUTTON_COPY_SKIP", "1");
    if (g_mutant == "action-unmuted") _putenv_s("ECHO_BUTTON_ACTION_UNMUTED", "1");
    if (g_mutant == "unique-ignored") _putenv_s("ECHO_BUTTON_UNIQUE_IGNORED", "1");
    if (buttons) {
        buttons_run(out_dir);
        std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
        return g_failures == 0 ? 0 : 1;
    }
    if (g_mutant == "first-instance") _putenv_s("ECHO_CANVAS_BIND_FIRST_INSTANCE", "1");
    if (g_mutant == "receiver-markers") _putenv_s("ECHO_PREVIEW_RECEIVER_MARKERS", "1");
    if (g_mutant == "shown-all") _putenv_s("ECHO_CANVAS_BIND_SHOWN_ALL", "1");
    if (g_mutant == "world-off") _putenv_s("ECHO_CANVAS_WORLD_OFF", "1");
    if (g_mutant == "button-own-script") _putenv_s("ECHO_SCENE_BUTTON_OWN_SCRIPT_ONLY", "1");
    if (g_mutant == "pass-maps-off") _putenv_s("ECHO_PREVIEW_CANVAS_PASS_MAPS_OFF", "1");
    if (g_mutant == "square-rt") _putenv_s("ECHO_CANVAS_SQUARE_RT", "1");
    if (g_mutant == "opaque-clear") _putenv_s("ECHO_CANVAS_OPAQUE_CLEAR", "1");
    if (g_mutant == "prepass-clip-off") _putenv_s("ECHO_PREVIEW_PREPASS_CANVAS_CLIP_OFF", "1");
    if (g_mutant == "kiosk-any-placement") _putenv_s("ECHO_KIOSK_ANY_PLACEMENT", "1");
    if (g_mutant == "curve-backwards") _putenv_s("ECHO_CANVAS_CURVE_BACKWARDS", "1");
    if (g_mutant == "held-face-off") _putenv_s("ECHO_CANVAS_HELD_FACE_OFF", "1");
    if (g_mutant == "page-switch-off") _putenv_s("ECHO_PAGE_PICKS_OFF", "1");
    if (g_mutant == "screen-surface-hidden") _putenv_s("ECHO_SCENE_SCREEN_SURFACE_HIDDEN", "1");
    const fs::path canvas_dir = test::corpus_dir() / "CUICanvasResourceWin10";
    const fs::path fonts_dir = test::corpus2_dir() / "CTTFontResourceWin10";
    const fs::path shader_dir = test::corpus_dir() / "CGStandaloneShaderResourceWin10";
    if (!fs::is_directory(canvas_dir) || !fs::is_directory(fonts_dir) || !fs::is_directory(shader_dir)) {
        std::printf("REFUSED  canvas_bind_tests: no corpus canvases, fonts or GUI shaders under %s\n", test::corpus_dir().string().c_str());
        return 2;
    }
    if (!out_dir.empty()) fs::create_directories(out_dir);

    if (screens) {
        screens_run(level, out_dir);
        std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
        return g_failures == 0 ? 0 : 1;
    }

    Corpus corpus;
    for (const auto& [key, path] : index_dir(fonts_dir)) {
        Result<codecs::TtFont> f = codecs::decode_tt_font(read_file(path));
        if (f.ok()) corpus.fonts.emplace(key, f.value());
    }
    for (const auto& [key, path] : index_dir(canvas_dir)) {
        Result<codecs::UiCanvas> c = codecs::decode_ui_canvas(read_file(path));
        if (c.ok()) corpus.canvases.emplace(key, c.value());
    }
    corpus.shaders = index_dir(shader_dir);
    corpus.ui_font = read_file(fs::path(ECHO_SOURCE_DIR) / "third_party" / "fonts" / "Inter-Regular.ttf");

    run(corpus, level, out_dir);
    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
