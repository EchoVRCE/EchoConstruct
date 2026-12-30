#include "agent/collision_entities.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/codecs/physics_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/renderer/live_scene.hpp>
#include <ui/collision_overlay.hpp>
#include <ui/controller.hpp>
#include <ui/object_ref.hpp>

#include "agent/bridge.hpp"
#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"

namespace echo::agent {
namespace {

constexpr std::string_view kPrefix = "col:";
constexpr std::size_t      kDeleteWithoutConfirm = 5;   // as delete's objects and lights
constexpr auto             kListingWait = std::chrono::seconds(30);   // as long as any read waits on the main thread

struct BlocksName {
    std::string_view        name;
    codecs::CollisionPreset preset;
};
// The collision card's "Stops" choices.
constexpr BlocksName kBlocks[] = {{"block_all", codecs::CollisionPreset::BlockAll},
                                  {"overlap_grabbable", codecs::CollisionPreset::OverlapGrabbable},
                                  {"players_pass", codecs::CollisionPreset::PlayersPass},
                                  {"disc_only", codecs::CollisionPreset::DiscOnly},
                                  {"teamed_players_only", codecs::CollisionPreset::TeamedPlayersOnly},
                                  {"blue_team_passes", codecs::CollisionPreset::BlueTeamPasses},
                                  {"orange_team_passes", codecs::CollisionPreset::OrangeTeamPasses},
                                  {"shots_only", codecs::CollisionPreset::ShotsOnly}};
constexpr std::string_view kCustomBlocks = "custom";

std::string handle_of(u64 key) { return std::string(kPrefix) + std::to_string(key); }

f32 area_of(std::span<const codecs::Triangle> triangles) {
    double sum = 0.0;
    for (const codecs::Triangle& t : triangles) {
        const double ux = t[1].x - t[0].x, uy = t[1].y - t[0].y, uz = t[1].z - t[0].z;
        const double vx = t[2].x - t[0].x, vy = t[2].y - t[0].y, vz = t[2].z - t[0].z;
        const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
        sum += 0.5 * std::sqrt(nx * nx + ny * ny + nz * nz);
    }
    return static_cast<f32>(sum);
}

std::string_view blocks_of(const codecs::BodyFilter& stored) {
    const codecs::BodyFilter filter = codecs::custom_collision_spec(stored).filter;
    for (const BlocksName& b : kBlocks) {
        const codecs::CollisionPresetSpec* spec = codecs::collision_preset_spec(static_cast<u32>(b.preset));
        if (spec != nullptr && spec->filter == filter) return b.name;
    }
    return kCustomBlocks;
}

// Sorted by key and named as the view names them: boxes and panels counted in order, a slab by its place in `decode`.
std::vector<Piece> named_pieces(std::vector<Piece> out, const ui::EditorController::CollisionDecode* decode) {
    std::sort(out.begin(), out.end(), [](const Piece& a, const Piece& b) { return a.key < b.key; });
    u32 boxes = 0, panels = 0;
    for (Piece& p : out) {
        if (p.kind == codecs::SmoothingKind::Box) {
            p.name = "Added collision box " + std::to_string(++boxes);
            continue;
        }
        if (p.kind == codecs::SmoothingKind::Panel) {
            p.name = "Added collision panel " + std::to_string(++panels);
            continue;
        }
        std::size_t number = 0;
        if (decode) {
            const auto at = std::lower_bound(decode->slabs.begin(), decode->slabs.end(), p.key,
                                             [](const codecs::CollisionSlab& s, u64 k) { return s.key < k; });
            if (at != decode->slabs.end() && at->key == p.key) number = static_cast<std::size_t>(at - decode->slabs.begin()) + 1;
        }
        p.name = number != 0 ? "Collision slab " + std::to_string(number) : "Collision slab";
    }
    return out;
}

std::vector<Piece> pieces_of(std::span<const ui::OverlayItem> items, const ui::EditorController::CollisionDecode* decode) {
    std::vector<Piece> out;
    out.reserve(items.size());
    for (const ui::OverlayItem& item : items)
        out.push_back(Piece{item.key, item.kind, item.edited, item.box, item.filter, area_of(item.triangles), {}});
    return named_pieces(std::move(out), decode);
}

// The collision view's pieces as they stand now: the view is brought current first (the drawn surface followed, then
// a build of the current document, edits and collision waited on), so a find never answers from before an edit.
// `error` gets the view's own message when the build of the current edit fails; nothing is listed then.
std::vector<Piece> current_pieces(ui::EditorController& c, const render::LiveScene* live, std::string& error) {
    const std::shared_ptr<const ui::EditorController::CollisionDecode> decode = c.cached_collision_decode();
    if (g_mutant_collision_records_only) {
        std::vector<Piece> out;
        for (const codecs::SmoothingCollision& r : c.smoothing_collision())
            if (!r.deleted) out.push_back(Piece{r.key, r.kind, !codecs::untouched(r), r.box, r.filter, area_of(codecs::smoothing_triangles(r)), {}});
        return named_pieces(std::move(out), decode.get());
    }
    ui::CollisionOverlay& overlay = ui::level_collision_overlay();
    if (live != nullptr) overlay.follow_render_mesh(live->mesh(), live->geometry_serial());
    if (g_mutant_collision_stale_listing) {   // the old reach: whatever build landed last
        overlay.refresh(c);
        if (overlay.view() == nullptr) overlay.wait(c);
    } else if (error = overlay.bring_current(c); !error.empty()) {
        return {};
    }
    return pieces_of(overlay.items(), decode.get());
}

// Main thread: the listing as it stands now, blocking on the build as the collision view does when it is shown.
std::shared_ptr<const CollisionPieces> pieces_now(ui::EditorController& c, const render::LiveScene* live) {
    auto out = std::make_shared<CollisionPieces>();
    out->session_open = c.session().is_open();
    if (out->session_open) out->pieces = current_pieces(c, live, out->error);
    EntityScope here;
    here.shell = &c;
    out->bake_stale = bake_stale_json(here);
    return out;
}

// What one poll item saw on the main thread.
struct ListingPoll {
    ui::CollisionPoll                      poll;
    std::shared_ptr<const CollisionPieces> ready;   // answered on main: no level open, or a listing mutant is armed
    Json                                   bake_stale;
};

bool names_collision(const Json& kinds) {
    if (kinds.is_null()) return true;
    return kinds.is_array() && std::ranges::any_of(kinds.items(), [](const Json& k) { return k.is_string() && k.as_string() == "collision"; });
}

// Whether a find query reaches the collision kind, its except/and/or scopes included (a scope without kinds takes the
// kinds of the query it sits in).
bool query_reaches_collision(const Json& q, bool inherited) {
    const bool here = q.find("kinds") ? names_collision(q["kinds"]) : inherited;
    if (here) return true;
    if (const Json* except = q.find("except"); except && except->is_object() && query_reaches_collision(*except, here)) return true;
    for (const char* combine : {"and", "or"}) {
        const Json* list = q.find(combine);
        if (list == nullptr || !list->is_array()) continue;
        for (const Json& sub : list->items())
            if (sub.is_object() && query_reaches_collision(sub, here)) return true;
    }
    return false;
}

bool reaches_collision(const Json& entry) {
    const std::string& k = entry["k"].as_string();
    if (k == "describe") return entry["kind"].as_string() == "collision" || entry["id"].as_string().starts_with(kPrefix);
    return k == "find" && query_reaches_collision(entry, true);
}

FieldDescriptor field(std::string label, FieldType type, std::string units, bool editable, std::string why = {}) {
    FieldDescriptor d;
    d.label = std::move(label), d.type = type, d.units = std::move(units), d.editable = editable, d.why_readonly = std::move(why);
    return d;
}

class CollisionAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "collision"; }
    std::string_view summary() const override {
        return "The collision pieces the collision view (View > Collision) lists (col:<n>): the level's invisible collision slabs, moved "
               "or not, and the collision boxes and panels added. set_fields moves or resizes one (pos, half_extents) or changes what it "
               "blocks; delete removes one or many in one undo step, and the export leaves them out.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor kind = field("kind", FieldType::Enum, {}, false, "a slab, box or panel stays one");
        kind.items = {"slab", "box", "panel"};
        FieldDescriptor half = field("half_extents", FieldType::Vec3, "m", true);
        half.aliases = {"size"};
        FieldDescriptor blocks = field("blocks", FieldType::Enum, {}, true);
        for (const BlocksName& b : kBlocks) blocks.items.emplace_back(b.name);
        blocks.items.emplace_back(kCustomBlocks);
        blocks.aliases = {"stops"};
        FieldDescriptor nearby = field("near", FieldType::Text, {}, false, "the nearest named object, to tell pieces apart");
        nearby.computed = true;
        return {field("name", FieldType::Text, {}, false, "names are fixed"),
                kind,
                field("edited", FieldType::Bool, {}, false, "true once it was moved, resized or changed"),
                field("pos", FieldType::Vec3, "m", true),
                half,
                field("area", FieldType::Number, "m2", false, "follows its size"),
                blocks,
                nearby};
    }
    std::vector<std::string_view> written_labels() const override { return {"pos", "half_extents", "blocks"}; }
    std::string listing_error(const EntityScope& scope) const override {
        const CollisionPieces* listing = listing_of(scope);
        return g_mutant_collision_no_listing_error || listing == nullptr ? std::string() : listing->error;
    }

    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        std::shared_ptr<const CollisionPieces> listing = scope.collision;
        if (listing == nullptr) {
            if (scope.shell == nullptr) return;
            // A caller on the main thread with no prefetch (an op's scope, a read inside an edit batch) builds it here.
            main_listing_ = pieces_now(const_cast<ui::EditorController&>(*scope.shell), scope.live);
            listing = main_listing_;
        } else if (perf::mutant("of6-worker-shares-adapter")) {
            main_listing_ = listing;
        }
        if (!listing->session_open) return;
        if (scope.shell != nullptr) near_labels_.clear();
        for (std::size_t i = 0; i < listing->pieces.size(); ++i) {
            const Piece& p = listing->pieces[i];
            if (!scope.unscoped && !scope.has_point(p.box.pos)) continue;
            Entity e;
            e.id = handle_of(p.key);
            e.pos = p.box.pos;
            if (scope.snap != nullptr) e.region = scope.snap->regions().primary(p.box.pos);
            e.key = {i, p.key, 0};
            if (!emit(std::move(e))) return;
        }
    }

    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const Piece* p = piece_of(listing_of(scope), e);
        if (p == nullptr) return {};
        FieldRead r;
        if (d.label == "name") r.value = Json(p->name);
        else if (d.label == "kind") r.value = Json(p->kind == codecs::SmoothingKind::Slab ? "slab" : p->kind == codecs::SmoothingKind::Box ? "box" : "panel");
        else if (d.label == "edited") r.value = Json(p->edited);
        else if (d.label == "pos") r.value = vec_json(p->box.pos);
        else if (d.label == "half_extents") r.value = vec_json(p->box.half, 3);
        else if (d.label == "area") r.value = num(p->area, 2);
        else if (d.label == "blocks") r.value = Json(std::string(blocks_of(p->filter)));
        else if (d.label == "near" && scope.snap != nullptr && scope.shell != nullptr) {
            if (g_mutant_collision_near_row_name) {
                const auto nearest = scope.snap->bvh().nearest(p->box.pos, 1, [&](u32 row) { return !scope.snap->row(row).name.empty(); });
                if (!nearest.empty()) r.value = Json(scope.snap->row(nearest.front().first).name);
            } else {
                const auto nearest = scope.snap->bvh().nearest(p->box.pos, 1, [&](u32 row) { return !near_label(scope, row).empty(); });
                if (!nearest.empty()) r.value = Json(near_label(scope, nearest.front().first));
            }
        }
        return r;
    }

    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status status;
        const auto refuse = [&status](std::string code, const std::string& message) {
            status.add(agent_error(std::move(code), "collision: " + message));
            return status;
        };
        std::optional<codecs::SmoothingCollision> record = ctx.shell.smoothing_record(e.key[1]);
        if (!record || record->deleted) return refuse("E_TARGET_GONE", ui::shown_key_text(e.id, ctx.shell.session().names(), &ctx.shell.document()) + " is no longer in the level");
        if (!fields.is_object() || fields.size() == 0) return refuse("E_ARGS", "fields holds pos, half_extents or blocks");
        for (std::size_t i = 0; i < fields.keys().size(); ++i) {
            const std::string& label = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (label == "pos") {
                Vec3 pos;
                if (!read_vec3(v, pos) || !std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z))
                    return refuse("E_FIELD_TYPE", "pos is [x,y,z] in metres");
                record->box.pos = pos;
            } else if (label == "half_extents" || label == "size") {
                Vec3 half;
                if (!read_vec3(v, half) || !(half.x > 0.f) || !(half.y > 0.f) || !(half.z > 0.f) || !std::isfinite(half.x + half.y + half.z))
                    return refuse("E_FIELD_RANGE", "half_extents is [x,y,z] in metres, each above 0");
                record->box.half = half;
                if (record->kind == codecs::SmoothingKind::Panel) record->box.half.z = codecs::kPanelHalfThickness;
            } else if (label == "blocks" || label == "stops") {
                const std::string name = v.is_string() ? v.as_string() : std::string();
                const auto row = std::ranges::find(kBlocks, std::string_view(name), &BlocksName::name);
                const codecs::CollisionPresetSpec* spec = row == std::end(kBlocks) ? nullptr : codecs::collision_preset_spec(static_cast<u32>(row->preset));
                if (spec == nullptr) {
                    return refuse("E_FIELD_ENUM", "blocks is block_all, overlap_grabbable, players_pass, disc_only, teamed_players_only, blue_team_passes, orange_team_passes or shots_only "
                                                  "(a custom filter goes through smoothing.filter {key:\"" + ui::shown_key_text(e.id, ctx.shell.session().names(), &ctx.shell.document()) + "\", custom})");
                }
                record->filter = spec->filter;
            } else if (label == "name" || label == "kind" || label == "edited" || label == "area") {
                return refuse("E_FIELD_READONLY", label + " is read only; pos, half_extents and blocks are written");
            } else {
                return refuse("E_FIELD_UNKNOWN", "no field " + label + " (pos, half_extents, blocks)");
            }
        }
        std::vector<codecs::SmoothingCollision> records = ctx.shell.smoothing_collision();
        std::erase_if(records, [&](const codecs::SmoothingCollision& s) { return s.key == record->key; });
        records.push_back(std::move(*record));
        return ctx.shell.set_smoothing_records(std::move(records), "Change collision piece");
    }

private:
    // main_listing_ is only touched on the main thread (a scope with a controller), except under the mutant.
    const CollisionPieces* listing_of(const EntityScope& scope) const {
        if (perf::mutant("of6-worker-shares-adapter")) return main_listing_.get();
        if (scope.collision != nullptr) return scope.collision.get();
        return scope.shell != nullptr ? main_listing_.get() : nullptr;
    }
    static const Piece* piece_of(const CollisionPieces* listing, const Entity& e) {
        const std::size_t i = static_cast<std::size_t>(e.key[0]);
        return listing != nullptr && i < listing->pieces.size() && listing->pieces[i].key == e.key[1] ? &listing->pieces[i] : nullptr;
    }

    // The object at snapshot row `row` as every picker names it, or "" when the row is no document object. A row's
    // own name will not do: stock rows have none, and a copy of an unnamed stock object has a hash-built "actor_<hex>".
    // Labels are made once per listing, and only for rows a nearest search reaches.
    const std::string& near_label(const EntityScope& scope, u32 row) const {
        const model::Document& doc = scope.shell->document();
        if (near_labels_.size() != scope.snap->size()) {
            near_labels_.assign(scope.snap->size(), std::nullopt);
            actor_by_nodeid_.clear();
            actor_by_nodeid_.reserve(doc.actors.size());
            for (const model::Actor& a : doc.actors) actor_by_nodeid_.emplace(static_cast<u64>(a.nodeid), &a);
        }
        std::optional<std::string>& label = near_labels_[row];
        if (!label) {
            const auto& r = scope.snap->row(row);
            const auto at = actor_by_nodeid_.find(r.nodeid);
            const model::Actor* actor = at == actor_by_nodeid_.end() ? nullptr : at->second->id == r.id ? at->second : model::find_actor(doc, r.id);
            label = actor == nullptr ? std::string() : ui::object_ref_label(doc, *actor, scope.shell->session().names(), &scope.shell->editor_labels());
        }
        return *label;
    }

    mutable std::shared_ptr<const CollisionPieces> main_listing_;
    mutable std::vector<std::optional<std::string>> near_labels_;
    mutable std::unordered_map<u64, const model::Actor*> actor_by_nodeid_;
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<CollisionAdapter>());
    return true;
}();

}  // namespace

Result<std::shared_ptr<const CollisionPieces>> prefetch_collision(Bridge& b, const Json& entry) {
    using Listing = Result<std::shared_ptr<const CollisionPieces>>;
    if (!reaches_collision(entry)) return Listing(std::shared_ptr<const CollisionPieces>());
    const auto deadline = std::chrono::steady_clock::now() + kListingWait;
    const auto busy = [] {
        return Listing(std::vector<Diagnostic>{agent_error("E_BUSY", "The collision view did not finish building within 30 s", "Retry the read.")});
    };
    const auto wait = std::make_shared<ui::CollisionWait>();   // shared: a poll item can outlive a worker that gave up
    for (;;) {
        MainResult<ListingPoll> pending = b.on_main<ListingPoll>(
            [wait, &b](ui::EditorController& c) {
                ListingPoll seen;
                EntityScope here;
                here.shell = &c;
                seen.bake_stale = bake_stale_json(here);
                if (!c.session().is_open() || g_mutant_collision_records_only || g_mutant_collision_stale_listing) {
                    seen.ready = pieces_now(c, b.live_scene());
                    return Result<ListingPoll>(std::move(seen));
                }
                ui::CollisionOverlay& overlay = ui::level_collision_overlay();
                if (const render::LiveScene* live = b.live_scene()) overlay.follow_render_mesh(live->mesh(), live->geometry_serial());
                seen.poll = overlay.poll_current(c, *wait);
                return Result<ListingPoll>(std::move(seen));
            },
            0.5, mcp::MainCost::FindOwned);
        if (pending.wait_until(deadline) != std::future_status::ready) return busy();
        Result<ListingPoll> answer = pending.get();
        if (!answer.ok()) return Listing(std::vector<Diagnostic>(answer.diagnostics().begin(), answer.diagnostics().end()));
        ListingPoll& seen = answer.value();
        if (seen.ready) return std::move(seen.ready);
        if (seen.poll.landed == nullptr && seen.poll.running.valid()) {
            if (seen.poll.running.wait_until(deadline) != std::future_status::ready) return busy();
            continue;
        }
        auto out = std::make_shared<CollisionPieces>();
        out->session_open = true;
        out->bake_stale = std::move(seen.bake_stale);
        if (const std::shared_ptr<const ui::CollisionLanded>& landed = seen.poll.landed) {
            out->pieces = pieces_of(landed->items ? std::span<const ui::OverlayItem>(*landed->items) : std::span<const ui::OverlayItem>(),
                                    landed->decode.get());
        } else {
            out->error = seen.poll.error.empty() ? std::string("The collision view could not start its build") : std::move(seen.poll.error);
        }
        return Listing(std::shared_ptr<const CollisionPieces>(std::move(out)));
    }
}

bool collision_only_find(const Json& args) {
    static constexpr std::string_view kCarried[] = {"name", "kind", "edited", "pos", "half_extents", "area", "blocks"};
    const auto carried = [](const Json& label) { return label.is_string() && std::ranges::find(kCarried, std::string_view(label.as_string())) != std::end(kCarried); };
    const Json& kinds = args["kinds"];
    if (!kinds.is_array() || kinds.size() != 1 || !kinds.items()[0].is_string() || kinds.items()[0].as_string() != "collision") return false;
    for (const char* key : {"where", "group_by", "to_file", "cursor", "except", "and", "or"}) {
        if (args.find(key)) return false;
    }
    if (const Json* fields = args.find("fields"); fields && (!fields->is_array() || !std::ranges::all_of(fields->items(), carried))) return false;
    if (const Json* filters = args.find("filters")) {
        if (!filters->is_array()) return false;
        for (const Json& f : filters->items())
            if (!f.is_object() || !carried(f["field"])) return false;
    }
    return true;
}

std::optional<u64> collision_piece_key(std::string_view handle) {
    if (!handle.starts_with(kPrefix)) return std::nullopt;
    handle.remove_prefix(kPrefix.size());
    u64 key = 0;
    const auto [end, ec] = std::from_chars(handle.data(), handle.data() + handle.size(), key);
    if (handle.empty() || ec != std::errc{} || end != handle.data() + handle.size()) return std::nullopt;
    return key;
}

std::optional<Result<OpResult>> delete_collision_pieces(OpContext& ctx, const Json& ids, bool confirmed) {
    std::vector<std::string> handles;
    if (ids.is_string()) handles.push_back(ids.as_string());
    else if (ids.is_array()) {
        for (const Json& id : ids.items()) handles.push_back(id.is_string() ? id.as_string() : std::string());
    }
    const auto is_piece = [](const std::string& h) { return h.starts_with(kPrefix); };
    if (handles.empty() || std::ranges::none_of(handles, is_piece)) return std::nullopt;
    if (!std::ranges::all_of(handles, is_piece)) return failed("E_ARGS", "delete: delete collision pieces and objects in separate ops");
    if (handles.size() > kDeleteWithoutConfirm && !confirmed) {
        return failed("E_CONFIRM_REQUIRED", "delete: " + std::to_string(handles.size()) + " collision pieces; pass confirm:true to delete more than " +
                                                std::to_string(kDeleteWithoutConfirm));
    }
    std::vector<u64> keys;
    keys.reserve(handles.size());
    const auto unknown = [](const std::string& h) {
        return failed("E_TARGET_UNKNOWN", "delete: \"" + h + "\" is not a collision piece of this level (find {kinds:[\"collision\"]} lists them)");
    };
    for (const std::string& h : handles) {
        const std::optional<u64> key = collision_piece_key(h);
        if (!key) return unknown(h);
        keys.push_back(*key);
    }
    const std::vector<std::optional<codecs::SmoothingCollision>> records = ctx.shell.smoothing_records(keys);
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (!records[i] || records[i]->deleted) return unknown(handles[i]);
    }
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    OpResult result;
    for (const u64 key : keys) result.removed.push_back(handle_of(key));
    result.resolved = static_cast<u32>(keys.size());
    return settle(ctx.shell.delete_smoothing(std::span<const u64>(keys)), std::move(result));
}

}  // namespace echo::agent
