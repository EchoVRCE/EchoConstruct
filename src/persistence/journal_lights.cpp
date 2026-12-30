// BAKE_LIGHTS_AUTHORING §6.1: light edits as journaled commands.
//
// A command names its lights by LightId. The snapshot stores each light's id and the loader restores it, so an
// id in a journal entry still names its light after a reload; owners are named by nodeid beside the ActorId and
// re-addressed when the entry is re-hosted, as every actor reference in this journal is.
#include <echo/persistence/journal_lights.hpp>

#include <echo/codecs/scene_emit.hpp>
#include <echo/document-model/document.hpp>
#include <echo/persistence/edit_ops.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kLightAdd = "LightAdd";
constexpr std::string_view kLightSet = "LightSet";
constexpr std::string_view kLightDelete = "LightDelete";

using Row = std::array<u8, model::kSceneLightRowBytes>;
constexpr std::size_t kRowPosition = 0x10, kRowOrientation = 0x34, kRowDirection = 0x54;

}  // namespace
namespace detail {
bool g_owner_scale_refuses = false;   // bake6_tests' owner-scale mutant
bool g_keep_one_sun_refuses = false;  // bake6_tests' open-sun-refuse mutant: open keeps every sun
}  // namespace detail
namespace {

// ECHO_BAKE_MUTANT=<name> brings back one refusal this file now heals: bake_heal3_tests' must-fails.
bool bake_mutant(std::string_view name) {
    static const std::string armed = [] {
        char* value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || value == nullptr) return std::string();
        std::string text(value);
        std::free(value);
        return text;
    }();
    return armed == name;
}

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}
Result<AuthoredCommand> refuse(std::string code, std::string message, std::string subject = {}) {
    return Result<AuthoredCommand>(std::vector<Diagnostic>{refusal(std::move(code), std::move(message), std::move(subject))});
}

// The owner as the journal holds it: the id for this session, the nodeid for every later one.
struct Owner {
    std::optional<ActorId>       id;
    std::optional<ActorNameHash> nodeid;
};

Owner owner_of(const model::Document& doc, std::optional<ActorId> id) {
    Owner o;
    if (!id) return o;
    o.id = id;
    if (const model::Actor* a = model::find_actor(doc, *id)) o.nodeid = a->nodeid;
    return o;
}

struct LightImage {
    LightId    id{};
    LightState state;
    Owner      owner;
};

LightImage image_of(const model::Document& doc, const model::SceneLight& light) {
    return {light.id, {light.name, light.pose, light.baked, light.row}, owner_of(doc, light.attached_to)};
}

bool same_trs(const Trs& a, const Trs& b) noexcept {
    return std::memcmp(&a, &b, sizeof(Trs)) == 0;
}
bool same_state(const LightState& a, const LightState& b) noexcept {
    return a.name == b.name && same_trs(a.pose, b.pose) && a.baked == b.baked && a.row == b.row;
}

void write_trs(ByteWriter& w, const Trs& t) {
    for (f32 v : {t.rot.x, t.rot.y, t.rot.z, t.rot.w, t.pos.x, t.pos.y, t.pos.z, t.scale.x, t.scale.y, t.scale.z}) w.f32v(v);
}
Trs read_trs(ByteReader& r) {
    Trs t;
    for (f32* v : {&t.rot.x, &t.rot.y, &t.rot.z, &t.rot.w, &t.pos.x, &t.pos.y, &t.pos.z, &t.scale.x, &t.scale.y, &t.scale.z})
        *v = r.f32v();
    return t;
}

void write_image(ByteWriter& w, const LightImage& image) {
    w.u32v(static_cast<u32>(image.id));
    w.str(image.state.name);
    write_trs(w, image.state.pose);
    w.boolv(image.state.baked);
    w.blob(image.state.row);
    w.boolv(image.owner.id.has_value());
    w.u32v(image.owner.id ? static_cast<u32>(*image.owner.id) : 0u);
    w.u64v(image.owner.nodeid ? static_cast<u64>(*image.owner.nodeid) : 0u);
}

// With a document, the owner is re-addressed by nodeid; one the document lacks makes the entry unresolved.
bool read_image(ByteReader& r, const model::Document* doc, bool* unresolved, LightImage& image) {
    image.id = static_cast<LightId>(r.u32v());
    image.state.name = r.str();
    image.state.pose = read_trs(r);
    image.state.baked = r.boolv();
    const std::vector<u8> row = r.blob();
    if (!r.ok() || row.size() != image.state.row.size()) return false;
    std::copy(row.begin(), row.end(), image.state.row.begin());
    const bool owned = r.boolv();
    const auto stored = static_cast<ActorId>(r.u32v());
    const auto nodeid = static_cast<ActorNameHash>(r.u64v());
    if (!r.ok()) return false;
    image.owner = {};
    if (!owned) return true;
    image.owner.nodeid = nodeid;
    image.owner.id = stored;
    if (doc != nullptr) {
        const model::Actor* found = model::find_actor_by_nodeid(*doc, nodeid);
        if (found == nullptr) {
            if (unresolved != nullptr) *unresolved = true;
            image.owner.id = ActorId{0};
        } else {
            image.owner.id = found->id;
        }
    }
    return true;
}

void write_into(model::DocumentEditor& e, const LightImage& image) {
    e.set_light_name(image.id, image.state.name);
    e.set_light_attachment(image.id, image.owner.id);
    e.set_light_pose(image.id, image.state.pose);
    e.set_light_baked(image.id, image.state.baked);
    e.set_light_row(image.id, image.state.row);
}

std::size_t image_bytes(const LightImage& image) { return sizeof image + image.state.name.size(); }

class LightAddCommand final : public model::Command {
public:
    LightAddCommand(LightImage image, std::optional<std::size_t> position, std::string label)
        : image_(std::move(image)), position_(position), label_(std::move(label)) {}
    void apply(model::DocumentEditor& e) override {
        e.restore_light(image_.id, position_.value_or(e.light_count()));
        write_into(e, image_);
    }
    void revert(model::DocumentEditor& e) override { e.remove_light(image_.id); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof(*this) + image_bytes(image_) + label_.size(); }

private:
    LightImage                 image_;
    std::optional<std::size_t> position_;
    std::string                label_;
};

struct LightChange {
    LightImage before;
    LightImage after;
};

class LightSetCommand final : public model::Command {
public:
    LightSetCommand(std::vector<LightChange> changes, std::string label, CommandId coalesce)
        : changes_(std::move(changes)), label_(std::move(label)), coalesce_(coalesce) {}
    void apply(model::DocumentEditor& e) override {
        for (const LightChange& c : changes_) write_into(e, c.after);
    }
    void revert(model::DocumentEditor& e) override {
        for (auto it = changes_.rbegin(); it != changes_.rend(); ++it) write_into(e, it->before);
    }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return coalesce_; }
    std::size_t approx_bytes() const override {
        std::size_t n = sizeof(*this) + label_.size();
        for (const LightChange& c : changes_) n += image_bytes(c.before) + image_bytes(c.after);
        return n;
    }

private:
    std::vector<LightChange> changes_;
    std::string              label_;
    CommandId                coalesce_;
};

struct RemovedLight {
    u32        index{};
    LightImage image;
};

// `removed` is in ascending index order, so restoring front to back puts each light back at its own index.
class LightDeleteCommand final : public model::Command {
public:
    LightDeleteCommand(std::vector<RemovedLight> removed, std::string label)
        : removed_(std::move(removed)), label_(std::move(label)) {}
    void apply(model::DocumentEditor& e) override {
        for (const RemovedLight& r : removed_) e.remove_light(r.image.id);
    }
    void revert(model::DocumentEditor& e) override {
        for (const RemovedLight& r : removed_) {
            e.restore_light(r.image.id, r.index);
            write_into(e, r.image);
        }
    }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t n = sizeof(*this) + label_.size();
        for (const RemovedLight& r : removed_) n += image_bytes(r.image);
        return n;
    }

private:
    std::vector<RemovedLight> removed_;
    std::string               label_;
};

AuthoredCommand make_add(LightImage image, std::optional<std::size_t> position, std::string label) {
    ByteWriter w;
    write_image(w, image);
    w.boolv(position.has_value());
    w.u32v(position ? static_cast<u32>(*position) : 0u);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kLightAdd);
    out.entry.payload = w.take();
    out.command = std::make_unique<LightAddCommand>(std::move(image), position, std::move(label));
    return out;
}

AuthoredCommand make_set(std::vector<LightChange> changes, std::string label, CommandId coalesce) {
    ByteWriter w;
    w.u32v(static_cast<u32>(changes.size()));
    for (const LightChange& c : changes) {
        write_image(w, c.before);
        write_image(w, c.after);
    }
    w.str(label);
    w.u64v(static_cast<u64>(coalesce));
    AuthoredCommand out;
    out.entry.kind = std::string(kLightSet);
    out.entry.payload = w.take();
    out.command = std::make_unique<LightSetCommand>(std::move(changes), std::move(label), coalesce);
    return out;
}

AuthoredCommand make_delete(std::vector<RemovedLight> removed, std::string label) {
    ByteWriter w;
    w.u32v(static_cast<u32>(removed.size()));
    for (const RemovedLight& r : removed) {
        w.u32v(r.index);
        write_image(w, r.image);
    }
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kLightDelete);
    out.entry.payload = w.take();
    out.command = std::make_unique<LightDeleteCommand>(std::move(removed), std::move(label));
    return out;
}

// The smallest image on disk: id, empty name, TRS, baked, row length, owner flag, id and nodeid.
constexpr std::size_t kMinImageBytes = 4 + 4 + 40 + 1 + 4 + 1 + 4 + 8;

AuthoredCommand read_add(ByteReader& r, const model::Document* doc, bool* unresolved) {
    LightImage image;
    if (!read_image(r, doc, unresolved, image)) return {};
    const bool positioned = r.boolv();
    const u32  position = r.u32v();
    std::string label = r.str();
    if (!r.ok() || image.id == LightId{0}) return {};
    return make_add(std::move(image), positioned ? std::optional<std::size_t>(position) : std::nullopt, std::move(label));
}

AuthoredCommand read_set(ByteReader& r, const model::Document* doc, bool* unresolved) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 2 * kMinImageBytes)) return {};
    std::vector<LightChange> changes(count);
    for (LightChange& c : changes) {
        if (!read_image(r, doc, unresolved, c.before) || !read_image(r, doc, unresolved, c.after)) return {};
        if (c.before.id != c.after.id || c.before.id == LightId{0}) return {};
    }
    std::string label = r.str();
    const auto coalesce = static_cast<CommandId>(r.u64v());
    if (!r.ok()) return {};
    return make_set(std::move(changes), std::move(label), coalesce);
}

AuthoredCommand read_delete(ByteReader& r, const model::Document* doc, bool* unresolved) {
    const u32 count = r.u32v();
    if (count == 0 || !r.plausible(count, 4 + kMinImageBytes)) return {};
    std::vector<RemovedLight> removed(count);
    for (std::size_t i = 0; i < removed.size(); ++i) {
        removed[i].index = r.u32v();
        if (!read_image(r, doc, unresolved, removed[i].image) || removed[i].image.id == LightId{0}) return {};
        if (i > 0 && removed[i].index <= removed[i - 1].index) return {};
    }
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_delete(std::move(removed), std::move(label));
}

LightImage sample_image(u32 id) {
    LightImage image;
    image.id = LightId{id};
    image.state.name = "lamp";
    image.state.pose.pos = {1.f, 2.f, 3.f};
    for (std::size_t i = 0; i < image.state.row.size(); ++i) image.state.row[i] = static_cast<u8>(i * 13 + id);
    image.owner.id = ActorId{7};
    image.owner.nodeid = static_cast<ActorNameHash>(0x1122334455667788ull);
    return image;
}

AuthoredCommand sample_add() { return make_add(sample_image(3), 1, "Add light"); }
AuthoredCommand sample_set() {
    LightChange change{sample_image(3), sample_image(3)};
    change.after.state.baked = false;
    change.after.owner = {};
    return make_set({change}, "Light colour", CommandId{0x51});
}
AuthoredCommand sample_delete() {
    return make_delete({RemovedLight{0, sample_image(2)}, RemovedLight{4, sample_image(5)}}, "Delete lights");
}

// ── Legality: an edit is refused when it leaves a check_lights finding the lights did not already have, so a
//    project opened with a bad light (LIGHT.INERT at open) can still be edited toward a legal one.
struct Census {
    std::set<std::pair<std::string, u32>> per_light;   // (code, LightId)
    std::size_t directionals{};
    std::size_t suns{};
};

u32 row_u32(const Row& row, std::size_t at) {
    u32 v = 0;
    std::memcpy(&v, row.data() + at, sizeof v);
    return v;
}

Census census(std::span<const model::SceneLight> lights) {
    Census c;
    for (const model::SceneLight& light : lights) {
        const Status one = model::check_lights(std::span<const model::SceneLight>(&light, 1));
        for (const Diagnostic& d : one.diagnostics()) c.per_light.emplace(d.code, static_cast<u32>(light.id));
        if (row_u32(light.row, 0x04) == static_cast<u32>(LightKind::Directional)) {
            ++c.directionals;
            if ((row_u32(light.row, 0x00) & model::kLightFlagSun) != 0) ++c.suns;
        }
    }
    return c;
}

Status new_findings(std::span<const model::SceneLight> before, std::span<const model::SceneLight> after) {
    const Census was = census(before);
    const Census now = census(after);
    std::vector<Diagnostic> found;
    const Status all = model::check_lights(after);
    for (std::size_t i = 0; i < after.size(); ++i) {
        const Status one = model::check_lights(after.subspan(i, 1));
        for (const Diagnostic& d : one.diagnostics()) {
            if (was.per_light.count({d.code, static_cast<u32>(after[i].id)}) != 0) continue;
            Diagnostic named = d;
            const std::string quoted = after[i].name.empty() ? "" : " '" + after[i].name + "'";
            const std::string alone = "light 0" + quoted;
            const std::string who = "light " + std::to_string(i) + quoted;
            if (named.message.rfind(alone, 0) == 0) named.message.replace(0, alone.size(), who);
            named.subject = who;
            found.push_back(std::move(named));
        }
    }
    for (const Diagnostic& d : all.diagnostics()) {
        if ((d.code == "LIGHT.DIR_SLOTS" && now.directionals > was.directionals) ||
            (d.code == "LIGHT.SUN_COUNT" && now.suns > was.suns))
            found.push_back(d);
    }
    return Status(std::move(found));
}

Result<AuthoredCommand> legal_or_refused(AuthoredCommand authored, std::span<const model::SceneLight> before,
                                         std::span<const model::SceneLight> after) {
    Status status = new_findings(before, after);
    if (!status.ok()) return Result<AuthoredCommand>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
    return Result<AuthoredCommand>(std::move(authored));
}

// The heals an author step made ride its command; a refused step reports only the refusal.
Result<AuthoredCommand> with_notes(Result<AuthoredCommand> authored, std::vector<Diagnostic> notes) {
    if (authored.ok()) {
        for (Diagnostic& d : notes) authored.add(std::move(d));
    }
    return authored;
}

Vec3 rotate_z(const Quat& q) noexcept {
    return {2.f * (q.x * q.z + q.w * q.y), 2.f * (q.y * q.z - q.w * q.x), 1.f - 2.f * (q.x * q.x + q.y * q.y)};
}

// §4.1: the row's position, orientation and direction are the light's resolved world pose.
void write_world_pose(Row& row, const Trs& world) {
    const f32 pos[3] = {world.pos.x, world.pos.y, world.pos.z};
    const f32 rot[4] = {world.rot.x, world.rot.y, world.rot.z, world.rot.w};
    const Vec3 dir = rotate_z(world.rot);
    const f32 axis[3] = {dir.x, dir.y, dir.z};
    std::memcpy(row.data() + kRowPosition, pos, sizeof pos);
    std::memcpy(row.data() + kRowOrientation, rot, sizeof rot);
    std::memcpy(row.data() + kRowDirection, axis, sizeof axis);
}
void copy_pose_bytes(Row& to, const Row& from) {
    std::memcpy(to.data() + kRowPosition, from.data() + kRowPosition, 12);
    std::memcpy(to.data() + kRowOrientation, from.data() + kRowOrientation, 16);
    std::memcpy(to.data() + kRowDirection, from.data() + kRowDirection, 12);
}

Result<Trs> world_pose(const model::Document& doc, const model::SceneLight& light) {
    if (!light.attached_to) return Result<Trs>(light.pose);
    return model::light_world_pose(doc, light);
}

template <class T>
Result<AuthoredCommand> refused_by(const Result<T>& failed) {
    return Result<AuthoredCommand>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

const model::SceneLight* find_light(const model::Document& doc, LightId id, std::size_t* index = nullptr) {
    for (std::size_t i = 0; i < doc.lights.size(); ++i) {
        if (doc.lights[i].id == id) {
            if (index) *index = i;
            return &doc.lights[i];
        }
    }
    return nullptr;
}

std::string light_word(LightId id) { return "light #" + std::to_string(static_cast<u32>(id)); }

}  // namespace

Result<AuthoredCommand> author_add_light(const model::Document& doc, const NewLight& add, std::string label) {
    std::vector<Diagnostic> healed;
    std::optional<std::size_t> position = add.position;
    if (position && *position > doc.lights.size()) {
        const std::string past = "the light's position " + std::to_string(*position) + " is past the end of the "
                                 + std::to_string(doc.lights.size()) + " lights";
        if (bake_mutant("light-position")) return refuse("LIGHT.POSITION", past);
        healed.push_back({Severity::Info, "LIGHT.POSITION", "The light was added last: " + past + ".", add.state.name, {}});
        position.reset();
    }
    std::optional<ActorId> owner = add.attached_to;
    if (owner && model::find_actor(doc, *owner) == nullptr) {
        if (bake_mutant("light-owner"))
            return refuse("LIGHT.OWNER_GONE", "the light is attached to an actor this document does not contain");
        healed.push_back({Severity::Warning, "LIGHT.OWNER_GONE",
                          "The object this light was to follow is not in the level, so the light was added on its own, "
                          "its position read as a place in the level.",
                          add.state.name, {}});
        owner.reset();
    }

    // Fresh against the document: an id deleted earlier in the history is not live in any state after this one.
    u32 max_id = 0;
    for (const model::SceneLight& l : doc.lights) max_id = std::max(max_id, static_cast<u32>(l.id));
    model::SceneLight light;
    light.id = LightId{max_id + 1};
    light.name = add.state.name;
    light.attached_to = owner;
    light.pose = add.state.pose;
    light.baked = add.state.baked;
    light.row = add.state.row;
    Result<Trs> world = world_pose(doc, light);
    if (!world.ok()) return refused_by(world);
    write_world_pose(light.row, world.value());
    // A level has one sun: a new sun beside the old one comes in as an ordinary directional light.
    if (model::read_fields(light).sun && !bake_mutant("light-sun")) {
        const auto sun = std::find_if(doc.lights.begin(), doc.lights.end(),
                                      [](const model::SceneLight& l) { return model::read_fields(l).sun; });
        model::LightFields plain = model::read_fields(light);
        plain.sun = false;
        if (sun != doc.lights.end() && model::write_fields(light, plain).ok()) {
            healed.push_back({Severity::Info, "LIGHT.SUN_COUNT",
                              "The level already has a sun" + (sun->name.empty() ? std::string() : " ('" + sun->name + "')")
                                  + ", so the new light is an ordinary directional light. Mark it as the sun to move the sun to it.",
                              light.name, {}});
        }
    }

    std::vector<model::SceneLight> after = doc.lights;
    after.insert(after.begin() + static_cast<std::ptrdiff_t>(position.value_or(after.size())), light);
    LightImage image = image_of(doc, light);
    return with_notes(legal_or_refused(make_add(std::move(image), position, std::move(label)), doc.lights, after),
                      std::move(healed));
}

Result<AuthoredCommand> author_set_light(const model::Document& doc, LightId id, const LightState& next, std::string label,
                                         CommandId coalesce) {
    std::size_t index = 0;
    const model::SceneLight* light = find_light(doc, id, &index);
    if (light == nullptr) return refuse("LIGHT.GONE", "this document has no " + light_word(id));
    std::vector<Diagnostic> healed;
    model::SceneLight edited = *light;
    edited.name = next.name;
    edited.pose = next.pose;
    edited.baked = next.baked;
    edited.row = next.row;
    const bool id_changed =
        std::memcmp(next.row.data() + model::kLightEngineIdOffset, light->row.data() + model::kLightEngineIdOffset, 8) != 0;
    if (id_changed) {
        if (bake_mutant("light-id"))
            return refuse("LIGHT.ID_FIXED", "a light's engine id is minted once and never changes; the edit changed it", light->name);
        std::memcpy(edited.row.data() + model::kLightEngineIdOffset, light->row.data() + model::kLightEngineIdOffset, 8);
        healed.push_back({Severity::Info, "LIGHT.ID_FIXED",
                          "The light kept its own engine id: the game knows a light by the id it was given, so the edit's id "
                          "was not used.",
                          light->name, {}});
    }
    // The pose bytes follow the pose: unchanged, they stay as stored (a stock row keeps its own bytes).
    if (same_trs(next.pose, light->pose)) {
        copy_pose_bytes(edited.row, light->row);
    } else {
        Result<Trs> world = world_pose(doc, edited);
        if (!world.ok()) return refused_by(world);
        write_world_pose(edited.row, world.value());
    }
    const LightImage before = image_of(doc, *light);
    LightImage after = image_of(doc, edited);
    if (same_state(before.state, after.state)) {
        if (id_changed)
            return refuse("LIGHT.ID_FIXED", "a light's engine id is minted once and never changes, and the edit changed nothing else",
                          light->name);
        return refuse("E1.EDIT.EMPTY", "The gesture changed nothing.", light->name);
    }

    std::vector<model::SceneLight> lights = doc.lights;
    lights[index] = edited;
    std::vector<LightChange> changes{LightChange{before, std::move(after)}};
    // A level has one sun: marking a light as the sun moves it there, in the same undo step.
    if (model::read_fields(edited).sun && !model::read_fields(*light).sun && !bake_mutant("light-sun")) {
        const std::string now_sun = edited.name.empty() ? std::string("This light") : "'" + edited.name + "'";
        for (std::size_t i = 0; i < lights.size(); ++i) {
            if (i == index || !model::read_fields(lights[i]).sun) continue;
            model::SceneLight was_sun = lights[i];
            model::LightFields plain = model::read_fields(was_sun);
            plain.sun = false;
            if (!model::write_fields(was_sun, plain).ok()) continue;
            changes.push_back(LightChange{image_of(doc, lights[i]), image_of(doc, was_sun)});
            healed.push_back({Severity::Info, "LIGHT.SUN_COUNT",
                              now_sun + " is the sun now; " + (was_sun.name.empty() ? std::string("the old sun") : "'" + was_sun.name + "'")
                                  + " stays a directional light. A level has one sun.",
                              edited.name, {}});
            lights[i] = std::move(was_sun);
        }
    }
    return with_notes(legal_or_refused(make_set(std::move(changes), std::move(label), coalesce), doc.lights, lights),
                      std::move(healed));
}

Result<AuthoredCommand> author_remint_light(const model::Document& doc, LightId id, std::string name, u64 engine_id,
                                            std::string label) {
    std::size_t index = 0;
    const model::SceneLight* light = find_light(doc, id, &index);
    if (light == nullptr) return refuse("LIGHT.GONE", "this document has no " + light_word(id));
    if (engine_id == 0) return refuse("LIGHT.ID_ZERO", "a light's engine id cannot be 0", light->name);
    for (const model::SceneLight& other : doc.lights) {
        if (model::light_engine_id(other) == engine_id)
            return refuse("LIGHT.ID_CLASH", "'" + other.name + "' already holds that engine id", light->name);
    }
    model::SceneLight edited = *light;
    edited.name = std::move(name);
    std::memcpy(edited.row.data() + model::kLightEngineIdOffset, &engine_id, sizeof engine_id);
    std::vector<model::SceneLight> lights = doc.lights;
    lights[index] = edited;
    std::vector<LightChange> changes{LightChange{image_of(doc, *light), image_of(doc, edited)}};
    return legal_or_refused(make_set(std::move(changes), std::move(label), CommandId{}), doc.lights, lights);
}

Result<AuthoredCommand> author_delete_lights(const model::Document& doc, std::span<const LightId> ids, std::string label) {
    if (ids.empty()) return refuse("E1.EDIT.EMPTY", "The gesture changed nothing.");
    std::vector<RemovedLight> removed;
    std::set<u32> seen;
    for (LightId id : ids) {
        std::size_t index = 0;
        const model::SceneLight* light = find_light(doc, id, &index);
        if (light == nullptr) return refuse("LIGHT.GONE", "this document has no " + light_word(id));
        if (!seen.insert(static_cast<u32>(id)).second) continue;
        removed.push_back({static_cast<u32>(index), image_of(doc, *light)});
    }
    std::sort(removed.begin(), removed.end(), [](const RemovedLight& a, const RemovedLight& b) { return a.index < b.index; });
    std::vector<model::SceneLight> after;
    after.reserve(doc.lights.size() - removed.size());
    for (const model::SceneLight& l : doc.lights) {
        if (seen.count(static_cast<u32>(l.id)) == 0) after.push_back(l);
    }
    return legal_or_refused(make_delete(std::move(removed), std::move(label)), doc.lights, after);
}

Result<AuthoredCommand> author_attach_light(const model::Document& doc, LightId id, std::optional<ActorId> owner,
                                            std::string label) {
    std::size_t index = 0;
    const model::SceneLight* light = find_light(doc, id, &index);
    if (light == nullptr) return refuse("LIGHT.GONE", "this document has no " + light_word(id));
    if (owner && model::find_actor(doc, *owner) == nullptr)
        return refuse("LIGHT.OWNER_GONE", "the light cannot follow an actor this document does not contain", light->name);
    if (owner == light->attached_to) return refuse("E1.EDIT.EMPTY", "The gesture changed nothing.", light->name);

    Result<Trs> world = world_pose(doc, *light);
    if (!world.ok()) return refused_by(world);
    std::vector<Diagnostic> told(world.diagnostics().begin(), world.diagnostics().end());
    model::SceneLight edited = *light;
    edited.attached_to = owner;
    edited.pose = world.value();
    if (owner) {
        // light_world_pose composes the local pose with the owner's own transform, so it is taken against that, scale included.
        Result<Trs> local = model::light_local_pose(model::find_actor(doc, *owner)->transform, world.value());
        if (local.ok()) {
            edited.pose = local.value();
        } else {
            if (detail::g_owner_scale_refuses) return refused_by(local);
            // A zero scale maps every local position onto the owner's origin, so the light stays on its own where it is.
            told.push_back({Severity::Warning, "LIGHT.OWNER_SCALE",
                            "Light '" + light->name + "' was not attached: the object it was to follow is scaled to zero "
                                "(or its scale is not a number), so the light stays on its own where it is.",
                            light->name, {}});
            if (!light->attached_to) return Result<AuthoredCommand>(std::move(told));   // nothing to change
            edited.attached_to.reset();
        }
    }
    std::vector<model::SceneLight> lights = doc.lights;
    lights[index] = edited;
    Result<AuthoredCommand> attached = legal_or_refused(
        make_set({LightChange{image_of(doc, *light), image_of(doc, edited)}}, std::move(label), CommandId{0}), doc.lights, lights);
    if (attached.has_value()) {
        for (Diagnostic& d : told) attached.add(std::move(d));
    }
    return attached;
}

Result<AuthoredCommand> author_detach_lights_of(const model::Document& doc, std::span<const ActorId> deleted,
                                                std::string label) {
    const std::set<ActorId> gone(deleted.begin(), deleted.end());
    // The pose the export writes for each light: kept bit for bit, a stock light still emits its stored row (F13)
    // and keeps its PVS bits, which a recomputed owner * local pose would lose to rounding.
    const Result<codecs::SceneLightTable> lowered = codecs::lower_scene_lights(doc);
    std::vector<model::SceneLight> lights = doc.lights;
    std::vector<LightChange> changes;
    for (std::size_t i = 0; i < lights.size(); ++i) {
        model::SceneLight& light = lights[i];
        if (!light.attached_to || gone.count(*light.attached_to) == 0) continue;
        Result<Trs> world = world_pose(doc, light);
        if (!world.ok()) return refused_by(world);
        if (lowered.has_value()) {
            for (const codecs::LoweredLight& l : lowered.value().lights) {
                if (l.doc_index != i) continue;
                f32 pos[3], rot[4];
                std::memcpy(pos, l.row.data() + kRowPosition, sizeof pos);
                std::memcpy(rot, l.row.data() + kRowOrientation, sizeof rot);
                world.value().pos = Vec3{pos[0], pos[1], pos[2]};
                world.value().rot = Quat{rot[0], rot[1], rot[2], rot[3]};
                break;
            }
        }
        LightChange change;
        change.before = image_of(doc, light);
        light.attached_to.reset();
        light.pose = world.value();
        change.after = image_of(doc, light);
        changes.push_back(std::move(change));
    }
    // No light follows a deleted actor: the step is empty and the actor delete's compound carries it anyway.
    return legal_or_refused(make_set(std::move(changes), std::move(label), CommandId{0}), doc.lights, lights);
}

Result<AuthoredCommand> author_light_compound(const model::Document& doc, std::vector<AuthoredCommand> parts,
                                              std::string label) {
    // The parts run on a copy through commands rebuilt from their own entries, so the parts handed back have
    // never been applied.
    model::Document scratch = doc;
    {
        model::CommandStack stack(scratch);
        for (AuthoredCommand& part : parts) {
            if (part.command == nullptr) return refuse("E1.COMPOUND.EMPTY_PART", "One step of this gesture was not built.", label);
            // Adds authored against one document all took the same fresh id; each later one takes the next. No
            // part can name such a light (it was not in the document it was authored against), so none follows.
            if (part.entry.kind == kLightAdd) {
                ByteReader r(part.entry.payload);
                LightImage image;
                if (read_image(r, nullptr, nullptr, image) && find_light(scratch, image.id) != nullptr) {
                    const bool positioned = r.boolv();
                    const u32 position = r.u32v();
                    std::string step_label = r.str();
                    if (!r.ok()) return refuse("PRJ.JOURNAL.BAD_PAYLOAD", "a light add in this gesture does not parse", label);
                    u32 max_id = 0;
                    for (const model::SceneLight& l : scratch.lights) max_id = std::max(max_id, static_cast<u32>(l.id));
                    image.id = LightId{max_id + 1};
                    part = make_add(std::move(image), positioned ? std::optional<std::size_t>(position) : std::nullopt,
                                    std::move(step_label));
                }
            }
            Result<AuthoredCommand> copy = rebind(part.entry);
            if (!copy.has_value()) return refused_by(copy);
            stack.apply(std::move(copy.value().command));
        }
        if (!stack.diagnostics().empty())
            return Result<AuthoredCommand>(std::vector<Diagnostic>(stack.diagnostics().begin(), stack.diagnostics().end()));
    }
    Status status = new_findings(doc.lights, scratch.lights);
    if (!status.ok()) return Result<AuthoredCommand>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
    return author_compound(std::move(parts), std::move(label));
}

std::vector<std::string> keep_one_sun(model::Document& doc) {
    std::vector<std::string> demoted;
    if (detail::g_keep_one_sun_refuses) return demoted;
    bool kept = false;
    for (model::SceneLight& light : doc.lights) {
        model::LightFields fields = model::read_fields(light);
        if (!fields.sun) continue;
        if (!kept) {
            kept = true;
            continue;
        }
        // A refused write leaves the light a sun, and check_lights_at_open still names it.
        model::SceneLight plain = light;
        fields.sun = false;
        if (!model::write_fields(plain, fields).ok()) continue;
        light = std::move(plain);
        demoted.push_back(light.name);
    }
    return demoted;
}

std::vector<Diagnostic> check_lights_at_open(const model::Document& doc) {
    const Status status = model::check_lights(doc.lights);
    std::vector<Diagnostic> out;
    for (const Diagnostic& d : status.diagnostics()) {
        Diagnostic e = d;
        e.severity = Severity::Blocking;
        e.message += " The project opens; export refuses until this light is fixed.";
        out.push_back(std::move(e));
    }
    return out;
}

namespace journal {
std::span<const Entry> light_journal_entries() noexcept {
    static const std::array<Entry, 3> kEntries{{
        {kLightAdd, &read_add, &sample_add},
        {kLightSet, &read_set, &sample_set},
        {kLightDelete, &read_delete, &sample_delete},
    }};
    return kEntries;
}
}  // namespace journal

}  // namespace echo::persist
