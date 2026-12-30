#include <ui/canvas_set.hpp>

#include <windows.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <cmath>
#include <iterator>
#include <optional>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/renderer/affine.hpp>
#include <echo/renderer/canvas_bind.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/scene.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/document_providers.hpp>
#include <ui/handle_math.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/screen_start.hpp>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

std::vector<u8> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::map<u64, fs::path> index_dir(const fs::path& dir) {
    std::map<u64, fs::path> out;
    std::error_code         ec;
    for (const fs::directory_entry& e : fs::directory_iterator(dir, ec)) {
        const std::string stem = echo::path_utf8(e.path().stem());
        u64 value = 0;
        if (stem.starts_with("0x") && std::from_chars(stem.data() + 2, stem.data() + stem.size(), value, 16).ec == std::errc{}) out.emplace(value, e.path());
        else out.emplace(static_cast<u64>(rad_hash(stem)), e.path());
    }
    return out;
}

fs::path exe_dir() {
    wchar_t path[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    return n == 0 || n == MAX_PATH ? fs::path{} : fs::path(path).parent_path();
}

// U0 names a receiver's targets as component indices on the actor; the renderer's remap hook is asked per
// scene placement. Every placement the receiver actor draws is a target: the bind substitutes only where the
// batch binds the row's texture, as the game's TextureOverride callback walks all of the model's materials.
std::vector<std::vector<u32>> placements_by_actor(const render::SceneData& scene) {
    std::vector<std::vector<u32>> out(scene.actor_ids.size());
    for (u32 p = 0; p < scene.placement_actor.size(); ++p)
        if (scene.placement_actor[p] < out.size()) out[scene.placement_actor[p]].push_back(p);
    return out;
}

// Per wanted texture: the scene placements whose batches sample it in a slot the bind substitutes, read the way
// the bind's find_shown reads them.
std::map<u64, std::vector<u32>> textured_placements(const render::PreviewRenderer& renderer, const std::set<u64>& wanted) {
    std::map<u64, std::vector<u32>> out;
    if (wanted.empty()) return out;
    const render::MeshScene&     mesh = renderer.live_scene().mesh();
    const render::MaterialScene& materials = renderer.material_scene();
    for (u32 b = 0; b < mesh.batches.size(); ++b) {
        const render::MeshBatch& batch = mesh.batches[b];
        for (const u32 texture : materials.canvas_slots(b)) {
            if (texture >= materials.textures.size() || !wanted.contains(materials.textures[texture].asset)) continue;
            std::vector<u32>& into = out[materials.textures[texture].asset];
            for (u32 i = 0; i < batch.instance_count; ++i) {
                const std::size_t slot = std::size_t{batch.first_instance} + i;
                if (slot >= mesh.instances.size()) break;
                into.push_back(mesh.instances[slot].pad);
            }
        }
    }
    for (auto& [texture, placements] : out) {
        std::sort(placements.begin(), placements.end());
        placements.erase(std::unique(placements.begin(), placements.end()), placements.end());
    }
    return out;
}

// A receiver whose material holds the replaced texture only in an input the preview never samples
// (MaterialScene::unsampled_textures) still gets the game's swap there, on the mesh row carrying that material.
// The preview shows the screen on a flat face over that row's box, facing out of its thinnest axis, in the
// receiver actor's frame like a ButtonFace. `placements` sorted.
std::optional<ButtonFace> held_texture_face(const render::PreviewRenderer& renderer, const std::vector<u32>& placements, u64 texture) {
    constexpr f32 kLift = 0.002f;   // clears the row's own front surface in depth
    if (texture == 0 || placements.empty()) return std::nullopt;
    // ECHO_CANVAS_HELD_FACE_OFF=1: canvas_bind_tests' held_face_off must-fail.
    std::size_t off = 0;
    if (getenv_s(&off, nullptr, 0, "ECHO_CANVAS_HELD_FACE_OFF") == 0 && off != 0) return std::nullopt;
    const render::MeshScene& mesh = renderer.live_scene().mesh();
    const std::vector<std::pair<u64, u32>>& held = renderer.material_scene().unsampled_textures;
    for (auto it = std::lower_bound(held.begin(), held.end(), std::pair<u64, u32>{texture, 0}); it != held.end() && it->first == texture; ++it) {
        if (it->second >= mesh.batches.size()) continue;
        const render::MeshBatch& batch = mesh.batches[it->second];
        bool on_receiver = false;
        for (u32 i = 0; i < batch.instance_count && !on_receiver; ++i) {
            const std::size_t slot = std::size_t{batch.first_instance} + i;
            if (slot >= mesh.instances.size()) break;
            on_receiver = std::binary_search(placements.begin(), placements.end(), mesh.instances[slot].pad);
        }
        if (!on_receiver) continue;
        const f32 lo[3]{batch.row_bounds.lo.x, batch.row_bounds.lo.y, batch.row_bounds.lo.z};
        const f32 hi[3]{batch.row_bounds.hi.x, batch.row_bounds.hi.y, batch.row_bounds.hi.z};
        int axis = 0;
        for (int k = 1; k < 3; ++k)
            if (hi[k] - lo[k] < hi[axis] - lo[axis]) axis = k;
        const int up = axis == 1 ? 2 : 1;
        const int across = 3 - axis - up;
        if (!(hi[up] > lo[up]) || !(hi[across] > lo[across])) continue;
        f32 out[3]{}, y[3]{}, centre[3]{};
        out[axis] = 1.f;
        y[up] = 1.f;
        const f32 x[3]{y[1] * out[2] - y[2] * out[1], y[2] * out[0] - y[0] * out[2], y[0] * out[1] - y[1] * out[0]};
        centre[axis] = hi[axis] + kLift;
        centre[up] = 0.5f * (lo[up] + hi[up]);
        centre[across] = 0.5f * (lo[across] + hi[across]);
        ButtonFace face{hi[across] - lo[across], hi[up] - lo[up], {}};
        for (int r = 0; r < 3; ++r) {
            face.local.m[r * 4 + 0] = x[r];
            face.local.m[r * 4 + 1] = y[r];
            face.local.m[r * 4 + 2] = out[r];
            face.local.m[r * 4 + 3] = centre[r];
        }
        return face;
    }
    return std::nullopt;
}

// Pages keep their number across edits: an edit re-points its row with a Remove+Insert that moves the actor to the
// end of the document, so row order is not stable, while the actor's id and its row ordinal are.
// ECHO_PAGES_IN_ROW_ORDER=1: screens_page_page_order's must-fail.
bool pages_in_row_order() {
    std::size_t n = 0;
    return getenv_s(&n, nullptr, 0, "ECHO_PAGES_IN_ROW_ORDER") == 0 && n != 0;
}

// The pages of a placed copy keep the order of the game's kiosk it was copied from: the ids of a copy are new, and
// others again once the map is reopened.
void sort_spot_pages(const model::Document& doc, const CanvasRowSet& rows, KioskSpot& k) {
    if (pages_in_row_order()) return;
    std::vector<u32> order(k.rows.size());
    for (u32 j = 0; j < order.size(); ++j) order[j] = j;
    const auto key = [&](u32 j) {
        const model::Actor*      actor = model::find_actor(doc, k.actors[j]);
        const std::optional<u64> copied = actor != nullptr ? persist::copied_nodeid(actor->name) : std::nullopt;
        const u64                source = copied && *copied != static_cast<u64>(actor->nodeid) ? *copied : 0;
        return std::pair{source, PagePick{k.actors[j], rows.rows[k.rows[j]].row}};
    };
    std::stable_sort(order.begin(), order.end(), [&](u32 a, u32 b) { return key(a) < key(b); });
    KioskSpot sorted{k.texture, k.at, {}, {}, k.curved, 0};
    for (const u32 j : order) sorted.rows.push_back(k.rows[j]), sorted.actors.push_back(k.actors[j]);
    k = std::move(sorted);
}

// The level's kiosks from its page table. A kiosk is the pages joined by a group or by one opening another; a page's
// screens are its panels plus those of the pages it opens, one page per group. Pages that show the same screens are one.
std::vector<KioskSpot> table_kiosks(const model::Document& doc, const CanvasRowSet& rows, const std::map<u32, u32>& draw_of_row,
                                    const render::CanvasSet& set, std::span<const KioskPageRow> pages) {
    std::map<ActorId, std::vector<u32>> strips;   // the rows drawn on their actor's own strip
    for (const auto& [r, draw] : draw_of_row)
        if (set.draws[draw].curve) strips[rows.rows[r].actor].push_back(r);
    std::map<u64, u32> page_at;
    for (u32 p = 0; p < pages.size(); ++p) page_at.emplace(pages[p].actor, p);

    std::vector<u32> group(pages.size()), kiosk(pages.size());
    for (u32 p = 0; p < pages.size(); ++p) group[p] = kiosk[p] = p;
    const auto root = [&](u32 p) {
        while (kiosk[p] != p) p = kiosk[p] = kiosk[kiosk[p]];
        return p;
    };
    const auto join = [&](u32 a, u32 b) {
        a = root(a), b = root(b);
        a < b ? kiosk[b] = a : kiosk[a] = b;
    };
    std::vector<bool> opened(pages.size());
    for (u32 p = 0; p < pages.size(); ++p) {
        for (const u64 other : pages[p].exclusive)
            if (const auto it = page_at.find(other); it != page_at.end()) group[it->second] = p, join(p, it->second);
        for (const u64 other : pages[p].opens)
            if (const auto it = page_at.find(other); it != page_at.end()) opened[it->second] = true, join(p, it->second);
    }

    struct Page { u32 at; u32 variant; std::vector<u32> rows; bool opened; bool first; };
    std::map<u32, std::vector<Page>> kiosks;
    std::set<u32>                    opens_itself;   // the kiosks with a page the game opens first
    for (u32 p = 0; p < pages.size(); ++p) {
        std::vector<const std::vector<u32>*> panels;
        std::size_t                          variants = 0;   // an actor with several screens shows one of them at a time
        std::set<u32>                        groups;
        std::vector<u32>                     visit{p};
        for (std::size_t v = 0; v < visit.size(); ++v) {
            const KioskPageRow& page = pages[visit[v]];
            if (!groups.insert(group[visit[v]]).second) continue;
            for (const u64 nodeid : page.panels) {
                const model::Actor* actor = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(nodeid));
                const auto          strip = actor != nullptr ? strips.find(actor->id) : strips.end();
                if (strip == strips.end()) continue;
                panels.push_back(&strip->second);
                variants = (std::max)(variants, strip->second.size());
            }
            for (const u64 other : page.opens)
                if (const auto it = page_at.find(other); it != page_at.end()) visit.push_back(it->second);
        }
        std::vector<Page>& into = kiosks[root(p)];
        if (pages[p].opens_itself) opens_itself.insert(root(p));
        for (u32 v = 0; v < variants; ++v) {
            Page page{p, v, {}, opened[p], pages[p].opens_itself && v == 0};
            for (const std::vector<u32>* panel : panels) page.rows.push_back((*panel)[std::min<std::size_t>(v, panel->size() - 1)]);
            std::sort(page.rows.begin(), page.rows.end());
            page.rows.erase(std::unique(page.rows.begin(), page.rows.end()), page.rows.end());
            const auto same = std::find_if(into.begin(), into.end(), [&](const Page& q) { return q.rows == page.rows; });
            if (same == into.end()) into.push_back(std::move(page));
            else same->opened = same->opened || page.opened, same->first = same->first || page.first;
        }
    }

    std::vector<KioskSpot> out;
    for (const auto& [first, shown] : kiosks) {
        if (shown.empty()) continue;
        std::map<u32, u32> uses;
        for (const Page& page : shown)
            for (const u32 r : page.rows) ++uses[r];
        KioskSpot k;
        k.curved = true;
        const auto first_page = std::find_if(shown.begin(), shown.end(), [](const Page& page) { return page.first; });
        // No script is known to open one of these pages: the first page another page opens stands in for it.
        const auto stand_in = std::find_if(shown.begin(), shown.end(), [](const Page& page) { return page.opened; });
        k.stock_known = first_page != shown.end();
        k.starts_closed = !k.stock_known && opens_itself.contains(first);
        if (k.stock_known) k.stock = static_cast<u32>(first_page - shown.begin());
        else if (stand_in != shown.end()) k.stock = static_cast<u32>(stand_in - shown.begin());
        for (const Page& page : shown) {
            const model::Actor* actor = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(pages[page.at].actor));
            const u32 own = *std::min_element(page.rows.begin(), page.rows.end(), [&](u32 a, u32 b) { return uses.at(a) < uses.at(b); });
            k.rows.push_back(own);
            k.actors.push_back(rows.rows[own].actor);
            k.picks.push_back(actor != nullptr ? PagePick{actor->id, page.variant} : PagePick{rows.rows[own].actor, rows.rows[own].row});
            k.page_rows.push_back(page.rows);
        }
        k.texture = set.draws[draw_of_row.at(k.rows[k.stock])].texture;
        const render::Mat4& at = set.draws[draw_of_row.at(k.rows[k.stock])].world;
        k.at = {at.m[0][3], at.m[1][3], at.m[2][3]};
        out.push_back(std::move(k));
    }
    return out;
}

// Rule 3 (design §12.10): an Override row whose receiver's placements never sample the row's texture (a lobby
// kiosk page: its receiver carries no screen model) shows on the nearest placement, within kKioskReach of its actor,
// whose material does. A placement without that texture is never used.
void resolve_kiosks(const render::PreviewRenderer& renderer, const model::Document& doc, const CanvasRowSet& rows, const std::map<ActorId, u32>& actor_index,
                    const std::map<u32, u32>& draw_of_row, const std::set<PagePick>& page_picks, const std::vector<KioskSpot>& table, render::CanvasSet& set,
                    LevelCanvases& out) {
    const auto kiosk_candidate = [&](u32 r, const render::CanvasDraw& d) {
        return d.mode == render::CanvasDrawMode::Override && d.texture != 0 && d.texture != ~u64{0} && rows.rows[r].receiver.has_value()
            && !d.curve;
    };
    // Rows without a surface of their own: those that share a place are the pages of one screen.
    struct Loose { u32 row; const render::CanvasDraw* draw; Vec3 at; };
    std::vector<Loose> loose;
    const auto add_loose = [&](u32 r, const render::CanvasDraw& d) {
        const auto actor = actor_index.find(rows.rows[r].actor);
        loose.push_back({r, &d, actor != actor_index.end() ? render::affine_translation(renderer.scene().actor_world[actor->second]) : Vec3{}});
    };
    // A small button's neighbours stand closer than a large screen's pages may, so the smaller of the two sets the
    // reach. Asked either way round the answer is the same, so the order of the objects cannot decide it.
    const auto share_place = [](const Loose& a, const Loose& b) {
        if (a.draw->texture != b.draw->texture || a.draw->curve.has_value() != b.draw->curve.has_value()) return false;
        f32 reach = 0.05f;
        for (const Loose* l : {&a, &b})
            if (l->draw->curve) reach = (std::min)({reach, l->draw->curve->width * 0.25f, l->draw->curve->height * 0.25f});
        return std::abs(a.at.x - b.at.x) <= reach && std::abs(a.at.y - b.at.y) <= reach && std::abs(a.at.z - b.at.z) <= reach;
    };
    std::set<u64> wanted;
    for (const auto& [r, draw] : draw_of_row)
        if (kiosk_candidate(r, set.draws[draw])) wanted.insert(set.draws[draw].texture);
    const std::map<u64, std::vector<u32>> textured = textured_placements(renderer, wanted);
    // A placement that already shows its own receiver's canvas on this texture is never taken over by a page.
    std::set<std::pair<u32, u64>> owned;
    for (const auto& [r, draw] : draw_of_row) {
        const render::CanvasDraw& d = set.draws[draw];
        if (!kiosk_candidate(r, d)) continue;
        const auto offered = textured.find(d.texture);
        if (offered == textured.end()) continue;
        for (const u32 p : d.placements)
            if (std::binary_search(offered->second.begin(), offered->second.end(), p)) owned.insert({p, d.texture});
    }
    const render::SceneData&              scene = renderer.scene();
    // ECHO_KIOSK_ANY_PLACEMENT=1: canvas_bind_tests' no_texture_match must-fail, any placement may be the surface.
    std::size_t      env = 0;
    std::vector<u32> every;
    if (getenv_s(&env, nullptr, 0, "ECHO_KIOSK_ANY_PLACEMENT") == 0 && env != 0)
        for (u32 p = 0; p < scene.placement_actor.size(); ++p) every.push_back(p);
    for (const auto& [r, draw] : draw_of_row) {
        render::CanvasDraw& d = set.draws[draw];
        if (!kiosk_candidate(r, d)) continue;
        const auto offered = textured.find(d.texture);
        const std::span<const u32> takers = offered != textured.end() ? std::span<const u32>(offered->second) : std::span<const u32>();
        const bool receiver_takes_it = std::any_of(d.placements.begin(), d.placements.end(), [&](u32 p) { return std::binary_search(takers.begin(), takers.end(), p); });
        if (receiver_takes_it) continue;
        const auto actor = actor_index.find(rows.rows[r].actor);
        std::optional<KioskTarget> best;
        if (actor != actor_index.end()) {
            const Vec3 from = render::affine_translation(scene.actor_world[actor->second]);
            for (const u32 p : every.empty() ? takers : std::span<const u32>(every)) {
                if (p >= scene.placement_actor.size() || scene.placement_actor[p] >= scene.actor_world.size() || owned.contains({p, d.texture})) continue;
                const Vec3 at = render::affine_translation(scene.actor_world[scene.placement_actor[p]]);
                const f32  dx = at.x - from.x, dy = at.y - from.y, dz = at.z - from.z;
                const f32  distance = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (distance <= kKioskReach && (!best || distance < best->distance)) best = KioskTarget{r, p, distance};
            }
        }
        if (!best) {
            ++out.kiosk_unmatched;
            add_loose(r, d);
            continue;
        }
        d.placements = {best->placement};
        out.kiosk_targets.push_back(*best);
    }
    std::set<u32> paged;   // rows the page table places
    for (const KioskSpot& k : table)
        for (const std::vector<u32>& page : k.page_rows) paged.insert(page.begin(), page.end());
    for (const auto& [r, draw] : draw_of_row) {
        if (!set.draws[draw].curve) continue;
        ++out.kiosk_curved;
        if (!paged.contains(r)) add_loose(r, set.draws[draw]);
    }
    std::vector<bool> placed(loose.size());
    for (std::size_t i = 0; i < loose.size(); ++i) {
        if (placed[i]) continue;
        placed[i] = true;
        KioskSpot                k{loose[i].draw->texture, loose[i].at, {}, {}, loose[i].draw->curve.has_value(), 0};
        std::vector<std::size_t> joined{i};
        for (std::size_t n = 0; n < joined.size(); ++n) {
            const Loose& page = loose[joined[n]];
            k.rows.push_back(page.row);
            k.actors.push_back(rows.rows[page.row].actor);
            for (std::size_t other = i + 1; other < loose.size(); ++other)
                if (!placed[other] && share_place(page, loose[other])) placed[other] = true, joined.push_back(other);
        }
        out.kiosk_spots.push_back(std::move(k));
    }
    for (KioskSpot& k : out.kiosk_spots) {
        sort_spot_pages(doc, rows, k);
        for (u32 j = 0; j < k.rows.size(); ++j) {
            k.page_rows.push_back({k.rows[j]});
            k.picks.push_back({k.actors[j], rows.rows[k.rows[j]].row});
        }
    }
    out.kiosk_spots.insert(out.kiosk_spots.end(), table.begin(), table.end());
    for (KioskSpot& k : out.kiosk_spots) {
        if (!k.curved) continue;
        k.shown = k.stock;
        for (u32 j = 0; j < k.picks.size(); ++j)
            if (page_picks.contains(k.picks[j])) k.shown = j;
        const std::vector<u32>& visible = k.page_rows[k.shown];
        for (const std::vector<u32>& page : k.page_rows)
            for (const u32 r : page)
                if (std::find(visible.begin(), visible.end(), r) == visible.end()) set.draws[draw_of_row.at(r)].curve.reset();
    }
}

// The UV test card a stock screen model wears until the game puts a canvas on it.
constexpr u64 kPlaceholderCard = 0x34DFBE67E4424F76ull;

// Pages: draws on identical (texture, placements). The shown one keeps its placements and the others give theirs
// up, so the bind's "later row wins" pick lands on the shown page whichever row it is.
void group_pages(const std::set<PagePick>& page_picks, render::CanvasSet& set, LevelCanvases& out) {
    std::map<std::pair<u64, std::vector<u32>>, std::vector<u32>> groups;
    for (u32 i = 0; i < set.draws.size(); ++i) {
        const render::CanvasDraw& d = set.draws[i];
        if (d.mode == render::CanvasDrawMode::Override && !d.placements.empty() && d.texture != 0 && d.texture != ~u64{0})
            groups[{d.texture, d.placements}].push_back(i);
    }
    for (auto& [key, draws] : groups) {
        if (draws.size() < 2) continue;
        if (!pages_in_row_order())
            std::stable_sort(draws.begin(), draws.end(), [&](u32 a, u32 b) { return out.draw_pick[a] < out.draw_pick[b]; });
        ScreenPageGroup g{key.first, key.second, std::move(draws), 0};
        g.shown = static_cast<u32>(g.draws.size() - 1);
        for (u32 k = 0; k < g.draws.size(); ++k)
            if (page_picks.contains(out.draw_pick[g.draws[k]])) g.shown = k;
        for (u32 k = 0; k < g.draws.size(); ++k)
            if (k != g.shown) set.draws[g.draws[k]].placements.clear();
        out.pages.push_back(std::move(g));
    }
}

}  // namespace

std::optional<u32> KioskSpot::page_of(u32 row) const {
    const auto holds = [&](const std::vector<u32>& page) { return std::find(page.begin(), page.end(), row) != page.end(); };
    if (shown < page_rows.size() && holds(page_rows[shown])) return shown;
    const auto page = std::find_if(page_rows.begin(), page_rows.end(), holds);
    if (page == page_rows.end()) return std::nullopt;
    return static_cast<u32>(page - page_rows.begin());
}

ChainedTextures::ChainedTextures(const fs::path& corpus, const fs::path& second) : a_(corpus), b_(second.empty() ? corpus : second) {}
bool ChainedTextures::fetch(Symbol64 asset, render::TextureBlobs& out) {
    if (document_ != nullptr && DocumentTextureProvider(document_, nullptr).fetch(asset, out)) return true;
    return a_.fetch(asset, out) || b_.fetch(asset, out);
}
bool ChainedTextures::fetch_packfile(Symbol64 asset, std::vector<u8>& out) { return a_.fetch_packfile(asset, out) || b_.fetch_packfile(asset, out); }

CanvasCorpus::CanvasCorpus(const fs::path& corpus) : root(corpus) {
    fs::path        font_root = corpus;
    std::error_code ec;
    if (!fs::is_directory(corpus / "CTTFontResourceWin10", ec)) {
        font_root.clear();
        std::vector<fs::path> siblings;
        for (const fs::directory_entry& e : fs::directory_iterator(corpus.parent_path(), ec))
            if (e.path() != corpus && fs::is_directory(e.path() / "CTTFontResourceWin10", ec)) siblings.push_back(e.path());
        std::sort(siblings.begin(), siblings.end());
        if (!siblings.empty()) font_root = siblings.front();
    }
    if (!font_root.empty())
        for (const auto& [key, path] : index_dir(font_root / "CTTFontResourceWin10"))
            if (Result<codecs::TtFont> f = codecs::decode_tt_font(read_file(path)); f.ok()) fonts.emplace(key, std::move(f.value()));
    canvas_files = index_dir(corpus / "CUICanvasResourceWin10");
    for (const auto& [key, path] : canvas_files)
        if (Result<codecs::UiCanvas> c = codecs::decode_ui_canvas(read_file(path)); c.ok()) canvases.emplace(key, std::move(c.value()));
    shaders = index_dir(corpus / "CGStandaloneShaderResourceWin10");
    textures = std::make_unique<ChainedTextures>(corpus, font_root);
    ui_font = read_file(exe_dir() / "ui" / "Inter-Regular.ttf");

    CanvasLayoutSources from;
    from.bytes = [this](u64 symbol) -> std::optional<std::vector<u8>> {
        const auto it = canvas_files.find(symbol);
        if (it == canvas_files.end()) return std::nullopt;
        std::vector<u8> bytes = read_file(it->second);
        if (bytes.empty()) return std::nullopt;
        return bytes;
    };
    from.fonts.font = [this](u64 s) -> const codecs::TtFont* {
        const auto f = fonts.find(s);
        return f == fonts.end() ? nullptr : &f->second;
    };
    from.children.canvas = [this](u64 s) -> const codecs::UiCanvas* {
        const auto c = canvases.find(s);
        return c == canvases.end() ? nullptr : &c->second;
    };
    layouts = std::make_unique<CanvasLayoutCache>(std::move(from));
}

render::CanvasRasterSources CanvasCorpus::sources() {
    render::CanvasRasterSources s;
    s.textures = textures.get();
    s.shader = [this](u64 symbol, std::vector<u8>& out) {
        const auto it = shaders.find(symbol);
        if (it == shaders.end()) return false;
        out = read_file(it->second);
        return !out.empty();
    };
    s.ui_font_ttf = ui_font;
    return s;
}

LevelCanvases bind_level_canvases(render::PreviewRenderer& renderer, const model::Document& doc, CanvasCorpus& corpus,
                                  LaunchNames names, const std::set<PagePick>& requested_picks, std::span<const PointerMeshRow> meshes,
                                  std::span<const KioskPageRow> pages) {
    // ECHO_PAGE_PICKS_OFF=1: canvas_bind_tests' page_switch_off must-fail.
    std::size_t                         picks_off = 0;
    const std::set<PagePick>            no_picks;
    const std::set<PagePick>&           page_picks = getenv_s(&picks_off, nullptr, 0, "ECHO_PAGE_PICKS_OFF") == 0 && picks_off != 0 ? no_picks : requested_picks;
    const CanvasRowSet                  rows = canvas_rows(doc);
    const render::SceneData&            scene = renderer.scene();
    const std::vector<std::vector<u32>> by_placement_actor = placements_by_actor(scene);
    std::map<ActorId, u32>              actor_index;
    for (u32 i = 0; i < scene.actor_ids.size(); ++i) actor_index.emplace(scene.actor_ids[i], i);
    std::map<std::pair<ActorId, u64>, const PointerMeshRow*> mesh_of;   // (actor, overridetexture)
    for (const PointerMeshRow& m : meshes)
        if (const model::Actor* a = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(m.actor)); a != nullptr)
            mesh_of.emplace(std::pair{a->id, m.texture}, &m);

    LevelCanvases out;
    auto          set = std::make_shared<render::CanvasSet>();
    corpus.textures->follow(doc);
    // One canvas shows differently on two actors whose scripts set it up differently: each look is its own entry.
    std::map<std::pair<u64, const render::CanvasQuads*>, u32> index_of;
    std::map<u32, u32> draw_of_row;
    // A button's model can be drawn without the texture its screen replaces (a flat material): the game then has no
    // surface to swap, so the preview shows the screen on the button's stand-in face rather than not at all.
    std::set<u64> replaced_textures;
    for (const CanvasRow& row : rows.rows)
        if (row.mode == CanvasMode::Override && row.texture != 0) replaced_textures.insert(row.texture);
    for (const SharedCanvasRow& shared : rows.shared)
        if (shared.texture != 0) replaced_textures.insert(shared.texture);
    std::set<ActorId> card_takers;   // actors with a screen that names the test card itself
    for (const CanvasRow& row : rows.rows)
        if (row.mode == CanvasMode::Override && row.texture == kPlaceholderCard && row.receiver) card_takers.insert(*row.receiver);
    for (const SharedCanvasRow& shared : rows.shared)
        if (shared.texture == kPlaceholderCard) card_takers.insert(shared.actor);
    replaced_textures.insert(kPlaceholderCard);
    const std::map<u64, std::vector<u32>> sampled = textured_placements(renderer, replaced_textures);
    const auto shows_texture = [&](const std::vector<u32>& placements, u64 texture) {
        const auto offered = sampled.find(texture);
        if (offered == sampled.end()) return false;
        return std::any_of(placements.begin(), placements.end(),
                           [&](u32 p) { return std::binary_search(offered->second.begin(), offered->second.end(), p); });
    };
    // [INFERRED] Arena's score panels replace a texture (ui_mpl_scoreboard_points_blue_clr) no stock material holds, and
    // their model wears only the test card; the game shows their canvas there. How it matches them is not known.
    const auto take_test_card = [&](render::CanvasDraw& d, ActorId receiver) {
        if (!d.curve && d.texture != 0 && !card_takers.contains(receiver) && !shows_texture(d.placements, d.texture) && shows_texture(d.placements, kPlaceholderCard))
            d.texture = kPlaceholderCard;
    };
    ScriptAssets          script_assets(doc, std::move(names));
    const ScreenPageSteps page_steps = screen_page_steps(doc);
    for (u32 r = 0; r < rows.rows.size(); ++r) {
        const CanvasRow& row = rows.rows[r];
        if (row.canvas == 0 || row.duplicate_of != CanvasRow::kNone) continue;
        const model::Actor* carrier = model::find_actor(doc, row.actor);
        CanvasLayout laid = corpus.layouts->get(doc, row.canvas, carrier != nullptr ? screen_start(*carrier, row.component, page_steps) : ScreenStart{});
        if (laid.starts_hidden) out.starts_hidden.insert(r);
        auto [it, inserted] = index_of.try_emplace({row.canvas, laid.quads.get()}, static_cast<u32>(set->canvases.size()));
        if (inserted) {
            set->reasons.push_back(laid.reason);
            set->canvases.push_back(std::move(laid.quads));
        }
        out.by_actor[row.actor].push_back({it->second, row.canvas});
        render::CanvasDraw d;
        d.canvas = it->second;
        d.mode = row.mode == CanvasMode::Override ? render::CanvasDrawMode::Override : render::CanvasDrawMode::Free;
        d.placement = row.placement == CanvasPlacement::World    ? render::CanvasDrawPlacement::World
                    : row.placement == CanvasPlacement::Docked   ? render::CanvasDrawPlacement::Docked
                                                                 : render::CanvasDrawPlacement::Unplaced;
        if (d.mode == render::CanvasDrawMode::Override && row.receiver)
            if (const auto a = actor_index.find(*row.receiver); a != actor_index.end()) d.placements = by_placement_actor[a->second];
        d.texture = row.texture;
        d.world = render::mat4_from_affine(row.world);
        d.pixels = row.pixels;
        d.scale_min = row.scale_min;
        d.scale_max = row.scale_max;
        d.billboard = row.billboard;
        place_by_script(script_assets, corpus.root, row.actor, d);
        if (d.mode == render::CanvasDrawMode::Override && row.receiver == row.actor)
            if (const auto a = actor_index.find(row.actor); a != actor_index.end()) {
                if (const auto m = mesh_of.find({row.actor, row.texture}); m != mesh_of.end() && (render::kiosk_on_strip_mutant() || !shows_texture(d.placements, row.texture))) {
                    const PointerMeshRow& mesh = *m->second;
                    d.curve = render::CanvasCurve{mesh.width, mesh.height, mesh.angle_deg, mesh.planes, {mesh.pivot[0], mesh.pivot[1]}};
                    d.world = render::mat4_from_affine(scene.actor_world[a->second]);
                } else if (row.button_face && !shows_texture(d.placements, row.texture)) {
                    d.curve = render::CanvasCurve{row.button_face->width, row.button_face->height, 0.f, 0, {0.5f, 0.5f}};
                    d.world = render::mat4_mul(render::mat4_from_affine(scene.actor_world[a->second]), render::mat4_from_affine(row.button_face->local));
                }
            }
        if (d.mode == render::CanvasDrawMode::Override && row.receiver && !d.curve && !shows_texture(d.placements, d.texture))
            if (const auto a = actor_index.find(*row.receiver); a != actor_index.end())
                if (const auto face = held_texture_face(renderer, d.placements, d.texture)) {
                    d.curve = render::CanvasCurve{face->width, face->height, 0.f, 0, {0.5f, 0.5f}};
                    d.world = render::mat4_mul(render::mat4_from_affine(scene.actor_world[a->second]), render::mat4_from_affine(face->local));
                }
        if (d.mode == render::CanvasDrawMode::Override && row.receiver) take_test_card(d, *row.receiver);
        draw_of_row.emplace(r, static_cast<u32>(set->draws.size()));
        set->draws.push_back(std::move(d));
        out.draw_actor.push_back(row.actor);
        out.draw_row.push_back(r);
        out.draw_source.push_back(r);
        out.draw_pick.push_back({row.actor, row.row});
    }
    resolve_kiosks(renderer, doc, rows, actor_index, draw_of_row, page_picks, table_kiosks(doc, rows, draw_of_row, *set, pages), *set, out);
    // A CSharedCanvasUICR row replaces its own `texture` with the source's RT, or the source canvas's texture when
    // unset (CSharedCanvasUICS::UpdateOverrideTexture).
    for (const SharedCanvasRow& shared : rows.shared) {
        if (!shared.source_row) continue;
        u32 source_row = *shared.source_row;
        if (rows.rows[source_row].duplicate_of != CanvasRow::kNone) source_row = rows.rows[source_row].duplicate_of;
        const auto source = draw_of_row.find(source_row);
        const auto a = actor_index.find(shared.actor);
        if (source == draw_of_row.end() || a == actor_index.end()) continue;
        render::CanvasDraw d = set->draws[source->second];
        if (d.mode != render::CanvasDrawMode::Override) continue;
        d.placements = by_placement_actor[a->second];
        d.texture = shared.texture != 0 ? shared.texture : rows.rows[source_row].texture;
        // The source's own stand-in face sits on the source actor; this actor shows the RT on its own model.
        d.curve.reset();
        if (!shows_texture(d.placements, d.texture))
            if (const auto face = held_texture_face(renderer, d.placements, d.texture)) {
                d.curve = render::CanvasCurve{face->width, face->height, 0.f, 0, {0.5f, 0.5f}};
                d.world = render::mat4_mul(render::mat4_from_affine(scene.actor_world[a->second]), render::mat4_from_affine(face->local));
            }
        take_test_card(d, shared.actor);
        out.by_actor[shared.actor].push_back({d.canvas, rows.rows[source_row].canvas});
        set->draws.push_back(std::move(d));
        out.draw_actor.push_back(shared.actor);
        out.draw_row.push_back(LevelCanvases::kNoRow);
        out.draw_source.push_back(source_row);
        out.draw_pick.push_back({shared.actor, LevelCanvases::kNoRow});
    }
    group_pages(page_picks, *set, out);
    out.set = set;
    out.status = renderer.set_canvases(std::move(set));
    // Only an actor whose canvas really shows on its mesh gives up its marker cube there.
    if (render::CanvasBind* bind = render::canvas_bind_of(renderer)) {
        // So does every page stacked at a spot whose strip is drawn.
        std::vector<u32> shown(bind->shown_placements().begin(), bind->shown_placements().end());
        for (const KioskSpot& k : out.kiosk_spots) {
            if (!k.curved) continue;
            for (const std::vector<u32>& page : k.page_rows)
                for (const u32 r : page)
                    if (const auto i = actor_index.find(rows.rows[r].actor); i != actor_index.end())
                        shown.insert(shown.end(), by_placement_actor[i->second].begin(), by_placement_actor[i->second].end());
        }
        renderer.set_canvas_shown_receivers(shown);
    }
    return out;
}

std::optional<Aabb> screen_box(const render::CanvasSet& set, u32 draw, const Trs& object) {
    const render::CanvasDraw&          d = set.draws[draw];
    std::optional<render::CanvasCurve> face = d.curve;
    render::Mat4                       world = d.world;
    if (!face) {
        const render::CanvasQuads* quads = d.canvas < set.canvases.size() ? set.canvases[d.canvas].get() : nullptr;
        if (quads == nullptr || d.mode != render::CanvasDrawMode::Free || d.placement != render::CanvasDrawPlacement::World) return std::nullopt;
        if (quads->header_mode != render::kCanvasModeWorld && quads->header_mode != render::kCanvasModeWorldRt) return std::nullopt;
        if (quads->facing == 1 || d.scale_min != d.scale_max || !(quads->authored[0] > 0.f)) return std::nullopt;
        face = render::CanvasCurve{d.scale_min, d.scale_min * quads->authored[1] / quads->authored[0], 0.f, 0, {quads->pivot[0], quads->pivot[1]}};
        for (int axis = 0; axis < 3; ++axis) {   // the game takes only the object's place and turn here
            const f32 length = std::hypot(world.m[0][axis], world.m[1][axis], world.m[2][axis]);
            if (!(length > 0.f)) return std::nullopt;
            for (int row = 0; row < 3; ++row) world.m[row][axis] /= length;
        }
    }
    Trs frame = object;
    frame.scale = {1.f, 1.f, 1.f};
    std::optional<Aabb> box;
    for (const render::CanvasCurveSegment& s : render::canvas_curve_segments(*face, world)) {
        for (const Vec4 uv : {Vec4{0.f, 0.f, 0.f, 1.f}, Vec4{1.f, 0.f, 0.f, 1.f}, Vec4{0.f, 1.f, 0.f, 1.f}, Vec4{1.f, 1.f, 0.f, 1.f}}) {
            const Vec4 at = render::mat4_transform(s.uv_to_world, uv);
            const Vec3 corner = inspect::world_to_local(frame, {at.x, at.y, at.z});
            if (!box) box = Aabb{corner, corner};
            box->lo = {(std::min)(box->lo.x, corner.x), (std::min)(box->lo.y, corner.y), (std::min)(box->lo.z, corner.z)};
            box->hi = {(std::max)(box->hi.x, corner.x), (std::max)(box->hi.y, corner.y), (std::max)(box->hi.z, corner.z)};
        }
    }
    return box;
}

}  // namespace echo::ui
