// FROMSCRATCH K8 owns this file (plan §10.7).
#include <ui/kit_catalog.hpp>

#include <echo/foundation/stream_sinks.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/document-model/kit_place.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/gated_insert.hpp>
#include <ui/generated_content.hpp>
#include <ui/map_templates.hpp>
#include <ui/scene_groups.hpp>
#include <ui/tube_assembly.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_set>

namespace echo::ui {
namespace {

KitUiMutant g_mutant = KitUiMutant::None;
bool        g_requires_heal_refuses = false;

constexpr f32 kGhostMinWidth = 1.f;    // a lone spawn point still shows a box you can see
constexpr f32 kGhostMinHeight = 2.f;   // about a player's height above the lowest member

const char* mode_chip(kits::KitMode mode) {
    switch (mode) {
        case kits::KitMode::Arena: return "Arena";
        case kits::KitMode::Combat: return "Combat";
        case kits::KitMode::Social: return "Social";
        case kits::KitMode::Any: break;
    }
    return "Any mode";
}

std::string title_of(std::string_view key, std::span<const kits::Kit> all) {
    for (const kits::Kit& k : all) {
        if (k.key == key) return k.title.empty() ? k.key : k.title;
    }
    return std::string(key);
}

// A Mint member as its minted copies are named after it: its local name, else (unnamed) its nodeid.
u64 mint_key(std::string_view local, u64 nodeid) {
    return local.empty() ? nodeid : static_cast<u64>(rad_hash(local));
}

u64 mint_key(const model::Actor& source) {
    const std::string_view name = source.name;
    return mint_key(name.substr(name.find_last_of('/') + 1), static_cast<u64>(source.nodeid));
}

u64 hash_bytes(std::span<const u8> bytes) {
    return static_cast<u64>(rad_hash(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
}

Status unknown_kit(std::string message) {
    Status status;
    status.add({Severity::Blocking, "KIT.UNKNOWN", std::move(message), {}, {}});
    return status;
}

void pad_footprint(Aabb& box) {
    for (auto [lo, hi] : {std::pair{&box.lo.x, &box.hi.x}, std::pair{&box.lo.z, &box.hi.z}}) {
        if (*hi - *lo >= kGhostMinWidth) continue;
        const f32 mid = (*lo + *hi) * 0.5f;
        *lo = mid - kGhostMinWidth * 0.5f;
        *hi = mid + kGhostMinWidth * 0.5f;
    }
    box.hi.y = std::max(box.hi.y, box.lo.y + kGhostMinHeight);
}

}  // namespace

void set_kit_ui_mutant(KitUiMutant mutant) { g_mutant = mutant; }
KitUiMutant kit_ui_mutant() { return g_mutant; }

KitCard kit_card(const kits::Kit& kit, std::span<const kits::Kit> all) {
    KitCard card;
    card.title = kit.title.empty() ? kit.key : kit.title;
    card.mode = mode_chip(kit.mode);
    card.line = kit.description.empty() ? "No description in the kit file." : kit.description;
    const std::size_t placed = static_cast<std::size_t>(
        std::count_if(kit.members.begin(), kit.members.end(), [](const kits::Member& m) { return m.pose == kits::Pose::Placed; }));
    const std::string total = std::to_string(kit.members.size()) + (kit.members.size() == 1 ? " object" : " objects");
    if (placed == kit.members.size()) card.count = total + ", all placed where you drop the kit.";
    else if (placed == 0) card.count = total + "; they keep the positions they have in " + kit.source + ".";
    else card.count = total + ", " + std::to_string(placed) + " placed where you drop the kit.";
    if (!kit.requires_kits.empty()) {
        std::string names;
        for (std::size_t i = 0; i < kit.requires_kits.size(); ++i) {
            if (i != 0) names += i + 1 == kit.requires_kits.size() ? " and " : ", ";
            names += title_of(kit.requires_kits[i], all);
        }
        card.needs = "Needs the " + names + (kit.requires_kits.size() == 1 ? " kit" : " kits") + " in the level first.";
    }
    if (kit.mode == kits::KitMode::Combat && g_mutant != KitUiMutant::NoWarRoomLine) {
        card.parent_line = "The war room is this map's parent level (Level Rules > Parent), not a room you place.";
    }
    return card;
}

// Some sets make no picture as a whole: Combat match is blank screens and floor fields, so it keeps its icon, and
// Combat weapons is hundreds of objects piled up, so one of its guns stands for it.
void choose_picture(KitShelfEntry& e) {
    constexpr u64 kGun = 0x01dd344c5f9c0d98;
    if (e.kit.key == "combat_match") e.preview_actors.clear();
    if (e.kit.key == "combat_weapons" && std::ranges::find(e.preview_actors, kGun) != e.preview_actors.end()) e.preview_actors = {kGun};
}

KitShelfEntry shelf_entry(const kits::Kit& kit, std::span<const kits::Kit> all, const model::Document* source) {
    KitShelfEntry e;
    e.kit = kit;
    e.card = kit_card(kit, all);
    // The preview key hashes "kit<key>|<source>" then "|<nodeid>p|f" per member: the same bytes as ever.
    foundation::HashInput identity(hash_bytes);
    identity << "kit" << kit.key << '|' << kit.source;
    e.preview_actors.reserve(kit.members.size());
    const bool one_tube = kit.key == tubes::kOneTubeKit;
    std::unordered_set<u64> shared;   // the pieces a tube shares with the others stand elsewhere
    if (one_tube && source != nullptr) shared = tubes::shared_pieces(tubes::load_tube_data(EditorController::data_folder_with("objects")), kit, *source);
    // A capture point is where its zone is; its markers stand all over the level it was cut from.
    const auto is_zone = [](const kits::Member& m) { return m.pose == kits::Pose::Placed && kits::root_role(m.why) == kits::Role::CaptureVolume; };
    const bool has_zone = std::ranges::any_of(kit.members, is_zone);
    for (const kits::Member& m : kit.members) {
        e.preview_actors.push_back(m.nodeid);
        identity << '|' << foundation::HexKey(m.nodeid) << (m.pose == kits::Pose::Placed ? 'p' : 'f');
        if (m.pose != kits::Pose::Placed) continue;
        ++e.placed;
        if (shared.contains(m.nodeid)) continue;
        const bool mint = one_tube || m.naming == kits::Naming::Mint;
        if (!mint) e.placed_keep.push_back(m.nodeid);
        const model::Actor* a = source ? model::find_actor_by_nodeid(*source, static_cast<ActorNameHash>(m.nodeid)) : nullptr;
        if (a == nullptr) continue;
        if (mint) e.placed_mint.push_back(mint_key(*a));
        if (has_zone && !is_zone(m)) continue;
        const Vec3& p = a->transform.pos;
        if (!e.has_footprint) e.footprint = {p, p};
        e.footprint.lo = {std::min(e.footprint.lo.x, p.x), std::min(e.footprint.lo.y, p.y), std::min(e.footprint.lo.z, p.z)};
        e.footprint.hi = {std::max(e.footprint.hi.x, p.x), std::max(e.footprint.hi.y, p.y), std::max(e.footprint.hi.z, p.z)};
        e.has_footprint = true;
    }
    choose_picture(e);
    if (e.has_footprint) pad_footprint(e.footprint);
    e.preview_key = identity.finish();
    return e;
}

const std::vector<kits::Kit>& installed_kits() {
    using Folder = std::pair<std::filesystem::path, std::filesystem::file_time_type>;
    static const std::vector<kits::Kit>             none;
    static std::mutex                               mutex;
    static std::map<Folder, std::vector<kits::Kit>> read;   // never emptied: callers keep the reference
    Folder folder{available_kits_dir(), {}};
    if (folder.first.empty()) return none;
    std::error_code ec;
    folder.second = std::filesystem::last_write_time(folder.first, ec);
    if (ec) return none;
    const std::lock_guard lock(mutex);
    if (const auto found = read.find(folder); found != read.end()) return found->second;
    std::vector<kits::Kit> kits;
    for (Result<kits::Kit>& kit : kits::read_kits(folder.first)) {
        if (kit.has_value()) kits.push_back(std::move(kit.value()));
    }
    if (kits.empty()) return none;
    return read.emplace(std::move(folder), std::move(kits)).first->second;
}

bool in_level_scope(std::string_view source, std::string_view open, LevelScope scope) {
    switch (scope) {
    case LevelScope::ThisLevel: return source == open;
    case LevelScope::OtherLevels: return source != open;
    case LevelScope::All: break;
    }
    return true;
}

KitShelf load_kit_shelf(const std::filesystem::path& kits_dir, const std::filesystem::path& corpus, const std::atomic<bool>* stop) {
    const auto started = std::chrono::steady_clock::now();
    KitShelf shelf;
    std::vector<kits::Kit> kits;
    for (Result<kits::Kit>& read : kits::read_kits(kits_dir)) {
        if (read.has_value()) {
            kits.push_back(std::move(read.value()));
            continue;
        }
        const auto& why = read.diagnostics();
        if (why.empty() || g_mutant == KitUiMutant::HidesUnreadKits) continue;
        if (why.front().code == "KIT.GRAMMAR.NO_FOLDER") {
            shelf.problems.push_back(why.front().message);
            continue;
        }
        const std::string file = echo::path_utf8(echo::path_from_utf8(why.front().subject).filename());
        std::string sentence = "The kit file " + (file.empty() ? std::string("in the kits folder") : file)
                               + " no longer reads, so its kit is missing from this list. " + why.front().message;
        if (why.size() > 1) sentence += " (" + std::to_string(why.size() - 1) + (why.size() == 2 ? " more problem" : " more problems") + " in the same file.)";
        shelf.problems.push_back(std::move(sentence));
    }
    if (kits.empty() && shelf.problems.empty()) shelf.problems.push_back("There are no kit files in " + echo::path_utf8(kits_dir) + ".");
    std::map<std::string, std::vector<std::size_t>> by_source;
    for (std::size_t i = 0; i < kits.size(); ++i) by_source[kits[i].source].push_back(i);
    shelf.entries.resize(kits.size());
    for (const auto& [level, members] : by_source) {
        if (stop != nullptr && *stop) break;
        Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus, level);
        const model::Document* source = loaded.has_value() ? &loaded.value()->doc : nullptr;
        for (const std::size_t i : members) {
            shelf.entries[i] = shelf_entry(kits[i], kits, source);
            if (source == nullptr) shelf.entries[i].problem = "Its source level " + level + " could not be read.";
        }
    }
    std::sort(shelf.entries.begin(), shelf.entries.end(),
              [](const KitShelfEntry& a, const KitShelfEntry& b) { return a.card.title < b.card.title; });
    shelf.load_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return shelf;
}

namespace {

Trs drop_pose(const kits::Kit& kit, const Vec3& point, const std::optional<Vec3>& own_object, f32 yaw = 0.f) {
    Trs at = kit.anchor;
    at.pos = point;
    if (own_object && stands_alone(kit)) {
        at.rot = kits::place_rotation({Quat{0.f, std::sin(yaw / 2), 0.f, std::cos(yaw / 2)}, {}}, kit.anchor.rot);
        const Vec3 lands = kits::place_point(kits::kit_placement(kit.anchor, at), *own_object);
        at.pos = {point.x * 2 - lands.x, point.y * 2 - lands.y, point.z * 2 - lands.z};
    }
    return at;
}

}  // namespace

Trs kit_drop_pose(const kits::Kit& kit, const Vec3& point, const model::Document* source) {
    if (stands_alone(kit)) return kit_drop_pose(shelf_entry(kit, std::span(&kit, 1), source), point);
    return drop_pose(kit, point, std::nullopt);
}

Trs kit_drop_pose(const KitShelfEntry& entry, const Vec3& point, f32 yaw) {
    const Aabb& box = entry.footprint;
    const Vec3  middle{(box.lo.x + box.hi.x) * 0.5f, box.lo.y, (box.lo.z + box.hi.z) * 0.5f};
    return drop_pose(entry.kit, point, entry.has_footprint ? std::optional(middle) : std::nullopt, yaw);
}

std::array<Vec3, 8> ghost_corners(const KitShelfEntry& entry, const Trs& at) {
    const kits::KitPlacement place = kits::kit_placement(entry.kit.anchor, g_mutant == KitUiMutant::GhostIgnoresAt ? entry.kit.anchor : at);
    const Aabb& b = entry.footprint;
    std::array<Vec3, 8> corners;
    for (int i = 0; i < 8; ++i) {
        const Vec3 corner{i & 1 ? b.hi.x : b.lo.x, i & 2 ? b.hi.y : b.lo.y, i & 4 ? b.hi.z : b.lo.z};
        corners[static_cast<std::size_t>(i)] = kits::place_point(place, corner);
    }
    return corners;
}

bool stands_alone(const kits::Kit& kit) { return kit.objective == "capture_point" || kit.key == tubes::kOneTubeKit; }

std::string objective_warning(const EditorController& c, const kits::Kit& kit) {
    if (kit.objective.empty() || gamemode::request_family(c) != "arena") return {};
    return (kit.title.empty() ? kit.key : kit.title) + " was added, but does nothing in an arena match as far as we know.";
}

KitLanding kit_landing(const kits::Kit& kit, const model::Document& doc, const Trs& at) {
    KitLanding landing{at, {}};
    if (stands_alone(kit)) return landing;
    for (const std::string& required : kit.requires_kits) {
        for (const model::KitInstance& instance : doc.level.kits) {
            if (instance.key != required) continue;
            landing.at = instance.at;
            landing.follows = required;
        }
    }
    return landing;
}

std::array<Vec3, 8> kit_ghost(const KitShelfEntry& entry, const model::Document& doc, const Trs& at) {
    return ghost_corners(entry, g_mutant == KitUiMutant::GhostAtCursor ? at : kit_landing(entry.kit, doc, at).at);
}

std::optional<std::array<f32, 2>> project_to_pixel(const render::FlyCamera& camera, const Vec3& world, u32 width, u32 height) {
    if (width == 0 || height == 0) return std::nullopt;
    const f32  w = static_cast<f32>(width), h = static_cast<f32>(height);
    const Vec4 clip = render::mat4_transform(camera.view_proj(w / h), Vec4{world.x, world.y, world.z, 1.f});
    if (clip.w <= 1e-4f) return std::nullopt;
    return std::array<f32, 2>{(clip.x / clip.w * 0.5f + 0.5f) * w, (0.5f - clip.y / clip.w * 0.5f) * h};
}

std::optional<std::string_view> kit_place_key(std::string_view spec) {
    constexpr std::string_view kPrefix = "kit:";
    if (!spec.starts_with(kPrefix) || spec.size() == kPrefix.size()) return std::nullopt;
    return spec.substr(kPrefix.size());
}

Status place_kit(EditorController& c, const KitShelfEntry& entry, const Trs& at, persist::KitFill fill, const persist::KitData* data) {
    const KitShelfEntry* one = &entry;
    return place_kits(c, std::span(&one, 1), at, fill, data);
}

Status place_kits(EditorController& c, std::span<const KitShelfEntry* const> entries, const Trs& at, persist::KitFill fill,
                  const persist::KitData* data) {
    std::vector<u32> before;
    before.reserve(c.document().actors.size());
    for (const model::Actor& a : c.document().actors) before.push_back(static_cast<u32>(a.id));
    std::sort(before.begin(), before.end());

    std::vector<kits::Kit>   group;
    std::vector<std::string> keys;
    std::unordered_set<u64>         keep;
    std::unordered_set<u64>         mint;
    for (const KitShelfEntry* entry : entries) {
        group.push_back(entry->kit);
        keys.push_back(entry->kit.key);
        keep.insert(entry->placed_keep.begin(), entry->placed_keep.end());
        mint.insert(entry->placed_mint.begin(), entry->placed_mint.end());
    }
    // place_kit_attempt brings a needed kit along from the shelf, so the controller leaves KIT.REQUIRES standing.
    const auto rules = std::ranges::find(group, std::string_view("combat_match"), &kits::Kit::key);
    std::optional<BatchScope> with_round_end;
    if (rules != group.end()) with_round_end.emplace(c, "Add " + (rules->title.empty() ? rules->key : rules->title), false);
    Status status = data != nullptr ? c.add_kits(group, *data, at, fill, false) : c.add_kits(keys, at, fill, false);
    if (!status.ok()) return status;
    if (with_round_end) {
        const Status ends = complete_combat_round(c);
        for (Diagnostic d : ends.diagnostics()) {
            d.severity = Severity::Warning;
            status.add(std::move(d));
        }
        with_round_end->commit();
    }

    std::vector<ActorId> placed;
    for (const model::Actor& a : c.document().actors) {
        if (std::binary_search(before.begin(), before.end(), static_cast<u32>(a.id))) continue;
        const std::optional<persistence::MintedName> minted = persistence::parse_minted(a.name);
        if (g_mutant == KitUiMutant::SelectsFixed || keep.contains(static_cast<u64>(a.nodeid)) || (minted && mint.contains(mint_key(minted->member_local, minted->member_nodeid)))) {
            placed.push_back(a.id);
        }
    }
    if (!placed.empty()) c.select(placed, SelectMode::Replace);
    if (std::vector<ActorId> tube; !placed.empty() && !(tube = tubes::placed_tube(c.document(), placed.back())).empty()) {
        const Result<std::string> folder = make_folder(c, tube, {}, "Launch tube", true);
        for (const Diagnostic& d : folder.diagnostics()) status.add(d);
    }
    return status;
}

namespace {

// Depth first, so each kit lands after the kits it needs: combat_payload needs combat_match, which needs
// combat_weapons, and Add too is offered once per refusal chain.
void push_needed(const std::string& key, std::span<const std::string> group, std::span<const KitShelfEntry> shelf,
                 std::vector<std::string>& visiting, std::vector<std::string>& out) {
    const auto holds = [&key](const auto& keys) { return std::find(keys.begin(), keys.end(), key) != keys.end(); };
    if (holds(group) || holds(out) || holds(visiting)) return;
    // A kit the shelf does not list (its file no longer reads, or is gone) is left to the placement, which
    // refuses it with the sentence saying why; Add too naming it would only say there is no such kit.
    const auto entry = std::find_if(shelf.begin(), shelf.end(), [&](const KitShelfEntry& e) { return e.kit.key == key; });
    if (entry == shelf.end()) return;
    visiting.push_back(key);
    for (const std::string& needed : entry->kit.requires_kits) push_needed(needed, group, shelf, visiting, out);
    visiting.pop_back();
    out.push_back(key);
}

}  // namespace

std::optional<KitOffer> kit_refusal_offer(const Status& status, const KitAttempt& refused, std::span<const KitShelfEntry> shelf) {
    const auto blocking = std::find_if(status.diagnostics().begin(), status.diagnostics().end(),
                                       [](const Diagnostic& d) { return d.severity == Severity::Blocking; });
    if (blocking == status.diagnostics().end()) return std::nullopt;
    const bool repeat = g_mutant == KitUiMutant::OffersRepeat;
    KitOffer offer;
    offer.refused = refused;
    offer.sentence = blocking->message;
    if (blocking->code == "KIT.REQUIRES") {
        const bool in_group = std::find(refused.kits.begin(), refused.kits.end(), blocking->subject) != refused.kits.end();
        if (!in_group && (repeat || !refused.tried_add_first)) {
            offer.add_first = blocking->subject;
            offer.add_first_title = blocking->subject;
            for (const KitShelfEntry& e : shelf) {
                if (e.kit.key == blocking->subject) offer.add_first_title = e.card.title;
            }
            std::vector<std::string> visiting;
            push_needed(offer.add_first, refused.kits, shelf, visiting, offer.add_first_kits);
        }
    } else {
        if (blocking->subject_id != 0) offer.show_me = blocking->subject_id;   // the subject itself is a shown name
        offer.missing_only = blocking->code == "KIT.ALREADY_HAS" && refused.fill != persist::KitFill::MissingOnly
                             && (repeat || !refused.tried_missing_only);
    }
    return offer;
}

KitAttempt missing_only_attempt(const KitOffer& offer) {
    KitAttempt next = offer.refused;
    next.fill = persist::KitFill::MissingOnly;
    next.tried_missing_only = true;
    return next;
}

KitAttempt add_first_attempt(const KitOffer& offer) {
    KitAttempt next = offer.refused;
    next.kits.insert(next.kits.begin(), offer.add_first_kits.begin(), offer.add_first_kits.end());
    next.tried_add_first = true;
    return next;
}

namespace {

Status place_attempt_kits(EditorController& c, const KitAttempt& attempt, std::span<const KitShelfEntry> shelf,
                          const persist::KitData* data) {
    std::vector<const KitShelfEntry*> group;
    for (const std::string& key : attempt.kits) {
        const auto it = std::find_if(shelf.begin(), shelf.end(), [&](const KitShelfEntry& e) { return e.kit.key == key; });
        if (it == shelf.end()) return unknown_kit("There is no kit named " + key + ".");
        group.push_back(&*it);
    }
    if (group.empty()) return unknown_kit("No kit was named.");
    // The asked-for kit is last; one that stands alone goes on the point, and a match it brings along goes around it.
    const KitShelfEntry& posed = stands_alone(group.back()->kit) ? *group.back() : *group.front();
    return place_kits(c, group, kit_drop_pose(posed, attempt.point, attempt.yaw), attempt.fill, data);
}

std::string kit_title(std::string_view key, std::span<const KitShelfEntry> shelf) {
    for (const KitShelfEntry& e : shelf) {
        if (e.kit.key == key) return e.card.title;
    }
    return std::string(key);
}

const Diagnostic* first_blocking(const Status& status) {
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Blocking) return &d;
    }
    return nullptr;
}

}  // namespace

void set_kit_requires_heal_mutant_for_test(bool refuse) noexcept { g_requires_heal_refuses = refuse; }

KitAttemptResult place_kit_attempt(EditorController& c, const KitAttempt& attempt, std::span<const KitShelfEntry> shelf,
                                   const persist::KitData* data) {
    KitAttemptResult result;
    result.status = place_attempt_kits(c, attempt, shelf, data);
    if (result.status.ok()) return result;
    result.offer = kit_refusal_offer(result.status, attempt, shelf);
    if (g_requires_heal_refuses || !result.offer || result.offer->add_first_kits.empty()) return result;

    // A kit that needs another kit brings it along in the same click, inserted first, as one undo entry.
    const KitAttempt healed = add_first_attempt(*result.offer);
    Status second = place_attempt_kits(c, healed, shelf, data);
    if (second.ok()) {
        const std::string needer = kit_title(attempt.kits.front(), shelf);
        for (const std::string& key : result.offer->add_first_kits) {
            second.add({Severity::Info, "KIT.REQUIRES.ADDED", "Added the " + kit_title(key, shelf) + " kit first, because " + needer
                                                                   + " needs it.", key, {}});
        }
        return {std::move(second), std::nullopt};
    }
    const Diagnostic* blocking = first_blocking(second);
    const bool cycle = blocking != nullptr && blocking->code == "KIT.REQUIRES"
                       && std::find(healed.kits.begin(), healed.kits.end(), blocking->subject) != healed.kits.end();
    if (cycle) {
        Status refused;
        refused.add({Severity::Blocking, "KIT.REQUIRES.CYCLE",
                     "The " + kit_title(blocking->subject, shelf) + " and " + kit_title(result.offer->add_first, shelf)
                         + " kits each need the other, so neither can be added on its own. Nothing was added.",
                     blocking->subject, {}});
        return {std::move(refused), std::nullopt};
    }
    std::optional<KitOffer> offer = kit_refusal_offer(second, healed, shelf);
    return {std::move(second), std::move(offer)};
}

}  // namespace echo::ui
