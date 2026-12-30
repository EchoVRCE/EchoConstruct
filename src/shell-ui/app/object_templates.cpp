#include "object_templates.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <future>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <imgui.h>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <ui/app_jobs.hpp>
#include <ui/finding_producers.hpp>
#include <ui/object_needs.hpp>
#include <ui/views.hpp>
#include <ui/volume_shapes.hpp>

#include "commands.hpp"
#include "frame_hooks.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "ui_test_hooks.hpp"

namespace echo::shell {

namespace {

constexpr const char* kPickerPopup = "##new_object_from_template";
constexpr const char* kMeshReason =
    "The game's own ones draw a model: import yours in Library > Mine and pick it here, or place one of the game's "
    "from the Library.";
constexpr const char* kMovingReason =
    "Its stock objects draw a model that moves with them, and an imported model places as a static prop: place a "
    "stock one from the Library.";

// An imported model places as a static prop, so only kinds whose stock objects draw a static model can use one.
bool draws_static_model(const ObjectKind& kind) {
    return std::ranges::any_of(kind.required, [](const ComponentNeed& need) {
        return need.system == codecs::static_instance_system();
    });
}

struct LoadJob {
    std::string             level;
    u64                     nodeid{};
    std::unordered_set<u64> keep;   // the kind's required and typical systems
    std::string             name;
};

struct TemplateLoad {
    std::optional<KindTemplate> loaded;
    std::string                 error;
};

struct Pending {
    CsNameHash                kind{};
    u64                       generation{};
    Vec3                      point{};
    std::optional<Quat>       rot;     // replaces the example's rotation (a decal facing its surface)
    std::string               level;   // the open level when it was asked for
    std::string               name;
    std::future<TemplateLoad> job;
};

struct Warming {
    u64                       generation{};
    std::future<TemplateLoad> job;
};

std::unordered_map<u64, KindTemplate> g_templates;   // by kind; references stay valid as it grows
std::unordered_map<u64, Warming>      g_warming;     // create_from_loaded_template's worker loads, by kind
u64                                   g_templates_generation{~u64{0}};
Pending                               g_pending;
bool                                  g_open_picker{};
std::optional<Vec3>                   g_picker_surface;
char                                  g_filter[64]{};

constexpr const char* kPropPopup = "##prop_model_picker";
const ui::UserText kShapeNames[] = {"Exact", "Tight wrap", "Simplified"};

// The prop kind chosen in the picker and the models offered for it, listed once when the model list opens.
struct PropPick {
    CsNameHash                 kind{};
    std::string                name;
    Vec3                       point{};
    bool                       open{};
    int                        shape{static_cast<int>(codecs::CollisionShape::Simplified)};
    std::vector<ui::PropModel> models;
};
PropPick g_prop;

Status refusal(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// "Spawn point" -> "spawn_point": the placed object's name says what it is and never repeats a stock
// host's name (blue_goal, game_frisbee), which the arena wiring would pick up.
std::string object_name_for(const std::string& kind_name) {
    std::string out;
    for (const unsigned char c : kind_name) {
        if (std::isalnum(c)) {
            out += static_cast<char>(std::tolower(c));
        } else if (!out.empty() && out.back() != '_') {
            out += '_';
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? std::string("object") : out;
}

LoadJob job_for(const ObjectKind& kind) {
    LoadJob job{kind.example_level, kind.example_nodeid, {}, object_name_for(kind.name)};
    for (const ComponentNeed& need : kind.required) job.keep.insert(static_cast<u64>(need.system));
    for (const ComponentNeed& need : kind.typical) job.keep.insert(static_cast<u64>(need.system));
    return job;
}

// Runs on a worker thread too: it owns everything it touches.
TemplateLoad load_template(const std::filesystem::path& corpus, const LoadJob& job) {
    TemplateLoad out;
    Result<std::unique_ptr<importers::LoadedLevel>> level = importers::import_level_document(corpus, job.level, false);
    if (!level.has_value() || !level.value()) {
        out.error = "The stock level " + job.level + " could not be read, so the template is unavailable.";
        return out;
    }
    model::Document& doc = level.value()->doc;
    const auto example = std::find_if(doc.actors.begin(), doc.actors.end(),
                                      [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == job.nodeid; });
    if (example == doc.actors.end()) {
        out.error = "The template's example object is missing from " + job.level + ".";
        return out;
    }
    // Cut before copying, so the template brings table states only for the components it keeps.
    std::erase_if(example->components,
                  [&](const model::ComponentInstance& c) { return !job.keep.contains(static_cast<u64>(c.system)); });
    Result<persist::ActorTemplate> made = persist::template_from_actor(doc, example->id);
    if (!made.has_value()) {
        out.error = made.diagnostics().empty() ? "The example object could not be copied."
                                               : made.diagnostics().front().message;
        return out;
    }
    made.value().name = job.name;
    // The shapes the example owns, and the zone it names, are its volume: without them the copy acts on nothing.
    if (const Status shaped = ui::attach_template_shapes(doc, *example, made.value()); !shaped.ok()) {
        out.error = "The shapes of the template's example in " + job.level + " could not be copied"
                    + (shaped.diagnostics().empty() ? std::string(".") : ": " + shaped.diagnostics().front().message);
        return out;
    }
    out.loaded = KindTemplate{std::move(made.value()), persist::source_level(doc, job.level), example->transform};
    return out;
}

const KindTemplate* cached_template(CsNameHash kind) {
    if (g_templates_generation != stock_census_generation()) {
        g_templates.clear();
        g_templates_generation = stock_census_generation();
    }
    const auto found = g_templates.find(static_cast<u64>(kind));
    return found == g_templates.end() ? nullptr : &found->second;
}

const KindTemplate& keep_template(CsNameHash kind, KindTemplate loaded) {
    (void)cached_template(kind);   // drops templates of an older census first
    return g_templates.insert_or_assign(static_cast<u64>(kind), std::move(loaded)).first->second;
}

const KindTemplate* template_for_kind(Shell& s, const ObjectKind& kind, Status& why) {
    if (const KindTemplate* kept = cached_template(kind.system)) return kept;
    TemplateLoad load = load_template(s.settings.corpus, job_for(kind));
    if (!load.loaded) {
        why = refusal("UI.TEMPLATE.LOAD", load.error);
        return nullptr;
    }
    return &keep_template(kind.system, std::move(*load.loaded));
}

Status unknown_kind() {
    return refusal("UI.TEMPLATE.UNKNOWN", stock_census_state() == CensusState::Ready
                                              ? "No stock object kind is named by that component."
                                              : "Object kinds are still being worked out from the stock levels.");
}

bool carries(const model::Actor& actor, CsNameHash system) {
    return std::any_of(actor.components.begin(), actor.components.end(),
                       [&](const model::ComponentInstance& c) { return c.system == system; });
}

std::size_t count_missing(const model::Actor& actor, const ObjectKind& kind) {
    return static_cast<std::size_t>(std::count_if(kind.required.begin(), kind.required.end(), [&](const ComponentNeed& need) {
        return need.addable && !carries(actor, need.system);
    }));
}

// Design 3.5: the new object's Unmet SetDefault needs, each authored against the level the earlier ones leave,
// joined to its placement so placing stays one undo step. A fix that refuses leaves the object placed and the need
// Unmet (the Inspector shows it); its reason comes back as a warning.
Status complete_set_defaults(Shell& s, ActorId id, const std::string& label) {
    if (g_setup_mutant == SetupMutant::TemplateIncomplete) return {};
    const model::Actor* actor = model::find_actor(s.controller.document(), id);
    if (actor == nullptr) return {};
    const ui::ProducerContext     session = ui::producer_context(s.controller);
    const ui::needs::NeedContext  ctx = needs_context(s.controller.document(), session, {}, nullptr);
    std::vector<const ui::needs::NeedRule*> rules;
    for (const ui::needs::NeedResult& need : ui::needs::evaluate(ui::needs::editor_registry(), ctx, *actor))
        if (need.state == ui::needs::NeedState::Unmet && need.rule->fix == ui::needs::FixKind::SetDefault) rules.push_back(need.rule);
    std::vector<persist::AuthoredCommand> parts;
    std::optional<model::Document>        scratch;   // copied only once a later fix must see an earlier one
    std::optional<model::CommandStack>    scratch_stack;
    Status warnings;
    for (std::size_t i = 0; i < rules.size(); ++i) {
        Result<persist::AuthoredCommand> part = ui::needs::author_need_fix(scratch ? *scratch : s.controller.document(), id, *rules[i]);
        if (!part.has_value()) {
            for (Diagnostic d : part.diagnostics()) {
                d.severity = Severity::Warning;
                warnings.add(std::move(d));
            }
            continue;
        }
        if (i + 1 < rules.size()) {
            if (!scratch) {
                scratch.emplace(s.controller.document());
                scratch_stack.emplace(*scratch);
            }
            part.value().command->apply(scratch_stack->editor());
        }
        parts.push_back(std::move(part.value()));
    }
    if (parts.empty()) return warnings;
    Status joined;
    if (g_setup_mutant == SetupMutant::TemplateTwoUndos) {
        Result<persist::AuthoredCommand> step = persist::author_compound(std::move(parts), label);
        joined = step.has_value() ? s.controller.submit_command(std::move(step.value()), label)
                                  : Status(std::vector<Diagnostic>(step.diagnostics().begin(), step.diagnostics().end()));
    } else {
        joined = s.controller.join_last_placement(std::move(parts), label);
    }
    for (const Diagnostic& d : warnings.diagnostics()) joined.add(d);
    return joined;
}

Status place(Shell& s, const ObjectKind& kind, const KindTemplate& tmpl, const Trs& at) {
    const std::string label = "Add " + lowercase(kind.name);
    Status placed = s.controller.place_template(tmpl.actor, at, tmpl.source, label);
    // place_template selects exactly what it placed: a template is one root.
    if (!placed.ok() || s.controller.selection().actors().size() != 1) return placed;
    const Status completed = complete_set_defaults(s, s.controller.selection().actors().front(), label);
    for (const Diagnostic& d : completed.diagnostics()) placed.add(d);
    return placed;
}

void report(Shell& s, const Status& status, const std::string& success) {
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d), d.message);
    }
    if (status.ok()) log(s, LogLevel::Success, success);
}

// The example's rotation and scale come along: a volume's scale is its size.
void place_at(Shell& s, const ObjectKind& kind, const KindTemplate& tmpl, Vec3 point, std::optional<Quat> rot = std::nullopt) {
    Trs at = tmpl.world;
    at.pos = point;
    if (rot) at.rot = *rot;
    const Status placed = place(s, kind, tmpl, at);
    report(s, placed, "Added a " + lowercase(kind.name) + ". Undo removes it.");
    if (placed.ok() && !kind.why_not_alone.empty()) toast(s, LogLevel::Warning, kind.why_not_alone);
}

bool request_create(Shell& s, const ObjectKind& kind, Vec3 point, std::optional<Quat> rot = std::nullopt) {
    if (const KindTemplate* kept = cached_template(kind.system)) {
        place_at(s, kind, *kept, point, rot);
        return true;
    }
    if (g_pending.job.valid()) {
        log(s, LogLevel::Warning, "Still preparing a " + g_pending.name + "; choose again once it is placed.");
        return false;
    }
    g_pending.kind = kind.system;
    g_pending.generation = stock_census_generation();
    g_pending.point = point;
    g_pending.rot = rot;
    g_pending.level = std::string(s.session().settings().level_name);
    g_pending.name = lowercase(kind.name);
    g_pending.job = ui::app_async([corpus = s.settings.corpus, job = job_for(kind)] {
        return load_template(corpus, job);
    });
    log(s, LogLevel::Info, "Preparing a " + g_pending.name + " from " + kind.example_level + "...");
    toast(s, LogLevel::Info, "The editor reads this from the game first and then places it.");
    return true;
}

void finish_pending(Shell& s) {
    if (!g_pending.job.valid() || g_pending.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    TemplateLoad load;
    try {
        load = g_pending.job.get();
    } catch (const std::exception&) {
        load.error = "Reading the stock level for the " + g_pending.name + " failed.";
    }
    if (!load.loaded) {
        log(s, LogLevel::Error, load.error);
        return;
    }
    const ObjectKind* kind = requirements_for(g_pending.kind);
    if (kind == nullptr || g_pending.generation != stock_census_generation()) {
        log(s, LogLevel::Warning, "The stock levels changed while the " + g_pending.name + " was prepared; choose it again.");
        return;
    }
    const KindTemplate& tmpl = keep_template(g_pending.kind, std::move(*load.loaded));
    if (!s.session().is_open() || s.session().settings().level_name != g_pending.level) {
        log(s, LogLevel::Info, "The " + g_pending.name + " is ready but was not placed: a different level is open now.");
        return;
    }
    place_at(s, *kind, tmpl, g_pending.point, g_pending.rot);
}

bool contains_folded(std::string_view text, std::string_view needle) {
    if (needle.empty()) return true;
    return std::search(text.begin(), text.end(), needle.begin(), needle.end(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
           }) != text.end();
}

void draw_kind_rows(Shell& s, std::string_view filter) {
    const bool  busy = g_pending.job.valid();
    const bool  has_imports = !s.controller.import_sources().empty();
    const float row_height = ImGui::GetTextLineHeight() * 2.f + ImGui::GetStyle().ItemSpacing.y;
    const float wrap = ImGui::GetFontSize() * 24.f;
    const std::span<const ObjectKind> kinds = object_kinds();
    int shown = 0;
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        const ObjectKind& kind = kinds[i];
        if (!contains_folded(kind.name, filter) && !contains_folded(kind.description, filter)) continue;
        ++shown;
        ImGui::PushID(static_cast<int>(i));
        const bool moving_prop = kind.needs_mesh && !draws_static_model(kind);
        const bool needs_import = kind.needs_mesh && !moving_prop && !has_imports;
        kit::BeginDisabled(moving_prop || needs_import || busy, "why.template.busy");
        const ImVec2 top = ImGui::GetCursorPos();
        const bool   chosen = kit::Selectable(kit::label("##kind"), false, ImGuiSelectableFlags_None, ImVec2(0.f, row_height));
        const bool   hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled);
        ImGui::SetCursorPos(top);
        kit::TextUnformatted(kit::text(kind.name.c_str()));
        kit::TextDisabled(kit::format("%s", kind.description.c_str()));
        kit::EndDisabled();
        ImGui::PopID();
        if (hovered && ImGui::BeginTooltip()) {
            ImGui::PushTextWrapPos(wrap);
            kit::TextUnformatted(kit::text(kind.summary.c_str()));
            if (moving_prop) {
                kit::TextColored(to_vec4(tok::warn), kit::format("%s", kMovingReason));
            } else if (needs_import) {
                kit::TextColored(to_vec4(tok::warn), kit::format("%s", kMeshReason));
            } else if (busy) {
                kit::TextDisabled(kit::format("Wait for the %s being prepared.", g_pending.name.c_str()));
            }
            if (kind.needs_mesh && !moving_prop && !needs_import && !busy) kit::TextDisabled("Choose one of your imported models next.");
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        if (chosen && kind.needs_mesh) {
            g_prop.kind = kind.system;
            g_prop.name = lowercase(kind.name);
            g_prop.point = g_picker_surface ? *g_picker_surface : viewport_centre_surface(s);
            g_prop.models = ui::prop_models(s.controller);
            g_prop.open = true;
            ImGui::CloseCurrentPopup();
            return;
        }
        if (chosen) {
            request_create(s, kind, g_picker_surface ? *g_picker_surface : viewport_centre_surface(s));
            ImGui::CloseCurrentPopup();
            return;
        }
    }
    if (shown == 0) kit::TextDisabled("No kind matches.");
}

void draw_prop_model_picker(Shell& s) {
    if (g_prop.open) {
        g_prop.open = false;
        ImGui::OpenPopup(kPropPopup);
    }
    ECHO_TEST_OPEN(kPropPopup);
    if (!ImGui::BeginPopup(kPropPopup)) return;
    kit::Text(kit::format("Model for the %s", g_prop.name.c_str()));
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.f);
    kit::Combo(kit::label("Collision"), &g_prop.shape, kShapeNames);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        kit::SetTooltip("How the collision is built from the model. Simplified is a coarse shell: cheap for the game "
                          "and close enough for most props. Exact keeps every face.");
    }
    ImGui::Separator();
    if (g_prop.models.empty()) kit::TextDisabled("No imported models. Import one in Library > Mine.");
    for (std::size_t i = 0; i < g_prop.models.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        const bool chosen = kit::Selectable(kit::label(g_prop.models[i].name.c_str()));
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip("Click to place it here, or drag it into the viewport.");
        if (ImGui::BeginDragDropSource()) {
            ImGui::SetDragDropPayload(kPropModelPayload, &i, sizeof i);
            kit::Text(kit::format("A %s drawing %s", g_prop.name.c_str(), g_prop.models[i].name.c_str()));
            ImGui::EndDragDropSource();
        }
        ImGui::PopID();
        if (chosen) {
            drop_prop_model(s, i, g_prop.point);
            ImGui::CloseCurrentPopup();
            break;
        }
    }
    ImGui::EndPopup();
}

}  // namespace

const KindTemplate* template_for(Shell& s, CsNameHash kind, Status& why) {
    refresh_stock_census(s);
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr) {
        why = unknown_kind();
        return nullptr;
    }
    return template_for_kind(s, *found, why);
}

Status create_from_template(Shell& s, CsNameHash kind, const Trs& at) {
    refresh_stock_census(s);
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr) return unknown_kind();
    if (found->needs_mesh) return refusal("UI.TEMPLATE.MESH", "A " + lowercase(found->name) + " cannot be made from a template. " + kMeshReason);
    Status why;
    const KindTemplate* tmpl = template_for_kind(s, *found, why);
    if (tmpl == nullptr) return why;
    return place(s, *found, *tmpl, at);
}

bool template_ready(Shell& s, std::string_view name) {
    refresh_stock_census(s);
    if (stock_census_state() == CensusState::Working) return false;
    const ObjectKind* kind = kind_named(name);
    if (kind == nullptr || kind->needs_mesh || cached_template(kind->system) != nullptr) return true;
    const auto [loading, started] = g_warming.try_emplace(static_cast<u64>(kind->system));
    if (started || loading->second.generation != stock_census_generation()) {
        loading->second = {stock_census_generation(), ui::app_async(load_template, s.settings.corpus, job_for(*kind))};
        return false;
    }
    return loading->second.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

Status create_from_loaded_template(Shell& s, CsNameHash kind, const Trs& at) {
    refresh_stock_census(s);
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr) return unknown_kind();
    if (found->needs_mesh) return refusal("UI.TEMPLATE.MESH", "A " + lowercase(found->name) + " cannot be made from a template. " + kMeshReason);
    if (const KindTemplate* kept = cached_template(kind)) return place(s, *found, *kept, at);
    const auto loading = g_warming.find(static_cast<u64>(kind));
    if (loading == g_warming.end() || loading->second.generation != stock_census_generation()) {
        g_warming.insert_or_assign(static_cast<u64>(kind), Warming{stock_census_generation(),
                                                                   ui::app_async(load_template, s.settings.corpus, job_for(*found))});
    } else if (loading->second.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        TemplateLoad load = loading->second.job.get();
        g_warming.erase(loading);
        if (!load.loaded) return refusal("UI.TEMPLATE.LOAD", load.error);
        return place(s, *found, keep_template(kind, std::move(*load.loaded)), at);
    }
    return refusal("UI.TEMPLATE.LOADING", "The " + lowercase(found->name) + " template is loading from " + found->example_level +
                                              "; try again in a moment.");
}

bool request_from_template(Shell& s, CsNameHash kind, Vec3 point, std::optional<Quat> rot) {
    refresh_stock_census(s);
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr || found->needs_mesh) {
        const Status why = found == nullptr ? unknown_kind()
                                            : refusal("UI.TEMPLATE.MESH", "A " + lowercase(found->name) + " cannot be made from a template. " + kMeshReason);
        for (const Diagnostic& d : why.diagnostics()) log(s, LogLevel::Error, d.message);
        return false;
    }
    return request_create(s, *found, point, rot);
}

const ObjectKind* kind_named(std::string_view name) {
    const std::string wanted = lowercase(std::string(name));
    for (const ObjectKind& kind : object_kinds()) {
        if (lowercase(kind.name) == wanted) return &kind;
    }
    return nullptr;
}

std::vector<CsNameHash> missing_required(const model::Actor& actor, CsNameHash kind) {
    std::vector<CsNameHash> missing;
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr) return missing;
    for (const ComponentNeed& need : found->required) {
        if (need.addable && !carries(actor, need.system)) missing.push_back(need.system);
    }
    return missing;
}

Status kind_refusals(const model::Actor& actor, CsNameHash kind) {
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr) return {};
    if (found->needs_mesh && ui::actor_model_asset(actor) == 0) {
        return refusal("UI.TEMPLATE.MESH", "Only an object with a model can become a " + lowercase(found->name) + ". " + kMeshReason);
    }
    std::string unaddable;
    for (const ComponentNeed& need : found->required) {
        if (need.addable || carries(actor, need.system)) continue;
        unaddable += (unaddable.empty() ? "" : ", ") + need.name;
    }
    Status status;
    if (!unaddable.empty()) {
        status.add({Severity::Warning, "UI.TEMPLATE.NOT_ADDABLE",
                    "Stock objects of this kind also carry " + unaddable + ", which the editor cannot add yet.", {}, {}});
    }
    return status;
}

Status make_object_a(Shell& s, ActorId id, CsNameHash kind) {
    refresh_stock_census(s);
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr) return unknown_kind();
    const model::Actor* actor = model::find_actor(s.controller.document(), id);
    if (actor == nullptr) return refusal("UI.TEMPLATE.NO_ACTOR", "The object is no longer in the level.");
    const Status checks = kind_refusals(*actor, kind);
    if (!checks.ok()) return checks;
    const std::vector<CsNameHash> adds = missing_required(*actor, kind);
    Status status = adds.empty() ? Status{} : s.controller.add_components(id, adds, "Make " + lowercase(found->name));
    for (const Diagnostic& d : checks.diagnostics()) status.add(d);
    return status;
}

Status add_component_with_required(Shell& s, ActorId id, CsNameHash system, std::string label) {
    refresh_stock_census(s);
    const model::Actor* actor = model::find_actor(s.controller.document(), id);
    if (actor == nullptr) return refusal("UI.TEMPLATE.NO_ACTOR", "The object is no longer in the level.");
    // The agent's add_component makes the same two calls (ops_components.cpp), so both add the same set.
    const Status checks = kind_refusals(*actor, system);
    if (!checks.ok()) return checks;
    std::vector<CsNameHash> systems{system};
    if (g_setup_mutant != SetupMutant::AddOneOnly) {
        model::Actor with = *actor;
        with.components.emplace_back().system = system;
        for (CsNameHash need : missing_required(with, system)) systems.push_back(need);
    }
    Status status = systems.size() == 1 ? s.controller.add_component(id, system, {}, std::move(label))
                                        : s.controller.add_components(id, systems, std::move(label));
    for (const Diagnostic& d : checks.diagnostics()) status.add(d);
    // The editor says what it added beyond the pick, as the agent's add_component does.
    const ObjectKind* kind = requirements_for(system);
    if (status.ok() && kind != nullptr) {
        for (std::size_t i = 1; i < systems.size(); ++i) {
            const auto need = std::ranges::find(kind->required, systems[i], &ComponentNeed::system);
            model::ComponentInstance named;
            named.system = systems[i];
            const std::string name = need != kind->required.end() && !need->name.empty() ? need->name : ui::component_display_name(named);
            status.add(Diagnostic{Severity::Info, "UI.COMPONENT.REQUIRED_ADDED",
                                  "Also added " + name + ", which every stock " + lowercase(kind->name) + " carries.", {}, {}});
        }
    }
    return status;
}

Status create_prop(Shell& s, CsNameHash kind, const ui::PropModel& model, Vec3 at, codecs::CollisionShape shape) {
    refresh_stock_census(s);
    const ObjectKind* found = requirements_for(kind);
    if (found == nullptr) return unknown_kind();
    if (!found->needs_mesh) {
        return refusal("UI.PROP.NOT_A_PROP", "Stock " + lowercase(found->name) + " objects draw no model; add one from the New "
                                             "object list instead.");
    }
    if (!draws_static_model(*found)) {
        return refusal("UI.PROP.MOVING", "Stock " + lowercase(found->name) + " objects draw a model that moves with them, "
                                         "and an imported model places as a static prop, so it cannot be one yet.");
    }
    ui::PropPlacement placement{model, at, shape, {}, "Add " + lowercase(found->name)};
    for (const ComponentNeed& need : found->required) {
        if (need.addable) placement.components.push_back(need.system);
    }
    ActorId placed{};
    Status  status = ui::place_prop(s.controller, placement, &placed);
    if (!status.ok()) return status;
    const model::Actor* actor = model::find_actor(s.controller.document(), placed);
    std::string unaddable;
    for (const ComponentNeed& need : found->required) {
        if (need.addable || actor == nullptr || carries(*actor, need.system)) continue;
        unaddable += (unaddable.empty() ? "" : ", ") + need.name;
    }
    if (!unaddable.empty()) {
        status.add({Severity::Warning, "UI.TEMPLATE.NOT_ADDABLE",
                    "Stock objects of this kind also carry " + unaddable + ", which the editor cannot add yet.", {}, {}});
    }
    return status;
}

void drop_prop_model(Shell& s, std::size_t index, Vec3 at) {
    if (index >= g_prop.models.size()) return;
    const ui::PropModel& model = g_prop.models[index];
    report(s, create_prop(s, g_prop.kind, model, at, static_cast<codecs::CollisionShape>(g_prop.shape)),
           "Added a " + g_prop.name + " drawing " + model.name + " with the components stock ones carry. Undo removes it.");
}

void draw_template_menu_items(Shell& s, std::optional<Vec3> surface) {
    const bool open = s.session().is_open();
    if (kit::MenuItem(kit::label(ICON_LC_PACKAGE_PLUS "  New object from template..."), nullptr, false, kit::EnabledIf{open, "why.menu.no_map"})) {
        g_open_picker = true;
        g_picker_surface = surface;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        kit::SetTooltip("Place a new object, such as a spawn point or a trigger zone, with the components and "
                          "values stock objects of its kind carry.");
    }
    const std::span<const ActorId> picked = s.controller.selection().actors();
    const model::Actor* actor = open && picked.size() == 1 ? model::find_actor(s.controller.document(), picked.front()) : nullptr;
    if (!kit::BeginMenu(kit::label(ICON_LC_WAND_SPARKLES "  Make this object a"),
                         actor != nullptr ? kit::EnabledIf{} : open ? kit::EnabledIf{false, "why.menu.select_one"} : kit::EnabledIf{false, "why.menu.no_map"})) {
        if (actor != nullptr && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            kit::SetTooltip("Add the components stock objects of the chosen kind always carry.");
        }
        return;
    }
    refresh_stock_census(s);
    switch (stock_census_state()) {
        case CensusState::Ready: break;
        case CensusState::Unavailable: kit::TextDisabled("No stock level could be read."); break;
        default: kit::TextDisabled("Working out object kinds from the stock levels..."); break;
    }
    const bool has_model = ui::actor_model_asset(*actor) != 0;
    char       label[160];
    for (const ObjectKind& kind : object_kinds()) {
        const std::size_t missing = count_missing(*actor, kind);
        if (missing == 0) {
            std::snprintf(label, sizeof label, "%s (has them all)", kind.name.c_str());
        } else {
            std::snprintf(label, sizeof label, "%s (adds %zu)", kind.name.c_str(), missing);
        }
        ImGui::PushID(&kind);
        const bool addable = missing > 0 && (!kind.needs_mesh || has_model);
        const bool chosen = kit::MenuItem(kit::gated_label(label), nullptr, false,
                                          kit::EnabledIf{addable, nullptr, ui::shown_text(missing == 0 ? "This object already has every component of this kind." : kMeshReason)});
        ImGui::PopID();
        if (addable && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
            kit::SetTooltip(kit::format("%s\n%s", kind.description.c_str(), kind.summary.c_str()));
        }
        if (chosen) {
            // The add re-enters the actor and may adopt a new census: nothing read here is touched after it.
            const std::string done = "Added the components a " + lowercase(kind.name) + " needs. Undo takes them back out.";
            const ActorId     id = actor->id;
            const CsNameHash  system = kind.system;
            report(s, make_object_a(s, id, system), done);
            break;
        }
    }
    ImGui::EndMenu();
}

void draw_template_picker(Shell& s) {
    if (!new_layout()) draw_setup_strip(s);   // Check map lists the same things
    finish_pending(s);
    draw_prop_model_picker(s);
    if (g_open_picker) {
        g_open_picker = false;
        g_filter[0] = '\0';
        ImGui::OpenPopup(kPickerPopup);
    }
    ECHO_TEST_OPEN(kPickerPopup);
    if (!ImGui::BeginPopup(kPickerPopup)) return;
    refresh_stock_census(s);
    const float em = ImGui::GetFontSize();
    kit::SubHeading("New object from template");
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(em * 26.f);
    kit::InputTextWithHint(kit::label("##filter"), "Search kinds", g_filter, sizeof g_filter);
    if (ImGui::BeginChild("##kinds", ImVec2(em * 26.f, em * 20.f))) {
        switch (stock_census_state()) {
            case CensusState::Ready: draw_kind_rows(s, g_filter); break;
            case CensusState::Working: kit::TextDisabled("Working out object kinds from the stock levels..."); break;
            case CensusState::Unavailable: kit::TextWrapped("No stock level could be read, so there are no templates."); break;
            case CensusState::NotStarted: kit::TextWrapped("Templates come from the stock levels, and none are listed yet."); break;
        }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
}

}  // namespace echo::shell
