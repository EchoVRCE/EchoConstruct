#include <ui/goal_flash_make.hpp>

#include <echo/foundation/keys.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/target_sets.hpp>
#include <ui/event_xref.hpp>
#include <ui/gated_insert.hpp>
#include <ui/session.hpp>
#include <ui/object_glow.hpp>

#include <algorithm>
#include <optional>
#include <unordered_map>

namespace echo::ui {
namespace {

std::vector<Diagnostic> refuse(std::string why) { return {Diagnostic{Severity::Blocking, "SCR.STARTER.FLASH", std::move(why), {}}}; }
std::vector<Diagnostic> diagnostics_of(const Status& s) { return {s.diagnostics().begin(), s.diagnostics().end()}; }

// No rebinder: like an attach, it leaves a hole in the saved history.
constexpr std::string_view kRelayEventsKind = "script.goal_flash_relays";

class RelayEventsCommand final : public model::Command {
public:
    RelayEventsCommand(EditorSession& session, std::vector<std::pair<std::string, u64>> relays, std::string label)
        : session_(session), relays_(std::move(relays)), label_(std::move(label)) {}
    void apply(model::DocumentEditor&) override {
        for (const auto& [full_name, hash] : relays_) session_.keep_step_event(full_name, hash);
    }
    void revert(model::DocumentEditor&) override {
        for (const auto& [full_name, hash] : relays_) session_.drop_step_event(hash);
    }
    std::string label() const override { return label_; }
    CommandId coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof *this + relays_.size() * 48; }

private:
    EditorSession&                           session_;
    std::vector<std::pair<std::string, u64>> relays_;
    std::string                              label_;
};

}  // namespace

std::vector<script::FlashTarget> goal_flash_targets(const EditorController& c, std::span<const script::Literal> objects) {
    const EditorController::GlowIndex& index = c.glow_index();
    std::unordered_map<u64, bool> laser_material;
    for (std::size_t i = 0; i < index.facts.size(); ++i) laser_material[index.material[i]] = index.facts[i]->first;
    std::vector<ActorId> ids;
    ids.reserve(objects.size());
    for (const script::Literal& o : objects) ids.push_back(static_cast<ActorId>(static_cast<u32>(o.bits)));
    std::vector<script::FlashTarget> out;
    for (const FlashRow& r : flash_rows(c, ids)) {
        script::ObjectRow row{{script::PinType::Actor, static_cast<u32>(r.actor), {}}, r.material, r.parameter,
                              static_cast<script::ModelPath>(r.path), r.restore};
        out.push_back({std::move(row), laser_material[r.material]});
    }
    return out;
}

Result<GoalFlashMade> make_goal_flash(EditorController& c, script::EventRegistry& events, const script::StarterLibrary& library,
                                      const script::NodeCatalog& catalog, const script::Starter& starter, std::string_view name,
                                      std::vector<script::StarterArg> args, std::string label) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (store == nullptr) return refuse("No level is open, so there is nowhere to add Goal flash.");
    const std::optional<ActorId> host = script::level_script_owner(c.document());
    if (!host) return refuse(script::attach_unavailable(c.document()));
    const std::string map = event_mint_map(c.session(), events);
    if (Result<keys::MapScopedKey> key = keys::map_scoped(map, name); !key.has_value())
        return refuse("Goal flash needs a graph name and a level name without '/' (level \"" + map + "\", graph \"" + std::string(name) + "\").");

    // The relays are named in a copy of the registry: the project keeps them only through the undo step below, so a
    // refused flash leaves no event behind and undoing a made one drops them again.
    script::EventRegistry named = events;
    std::vector<std::pair<std::string, u64>> relays;
    for (const char* relay : {"blue_relay", "orange_relay"}) {
        if (std::ranges::any_of(args, [&](const script::StarterArg& a) { return a.name == relay && a.value.bits != 0; })) continue;
        const std::string wanted = std::string(name) + (relay[0] == 'b' ? "_blue_goal" : "_orange_goal");
        const u64 hash = named.mint(map, named.free_local_name(map, wanted));
        if (hash == 0) return refuse("Goal flash could not make its relay event: " + named.last_refusal());
        relays.emplace_back(named.find(hash)->name, hash);
        if (perf::mutant("relay_mint_early")) c.session().add_project_event(relays.back().first, hash);   // must-fail goal_flash_scan_relay_mint_early
        std::erase_if(args, [&](const script::StarterArg& a) { return a.name == relay; });
        args.push_back({relay, {script::PinType::Symbol, hash, {}}});
    }

    const std::size_t lights = script::runtime_lights_of(c.document()).size();
    const script::FlashRowsFn rows = [&](std::span<const script::Literal> objects) { return goal_flash_targets(c, objects); };
    script::FlashMade made = script::instantiate_flash(library, catalog, starter.key, gamemode::request_family(c), args, lights, rows,
                                                       script::expand_rules());
    if (made.graphs.empty()) return refuse(made.refusal);

    // Every taken name is a stored graph, so the store's size bounds the search.
    std::string base(name);
    const auto taken = [&](const std::string& b) {
        return std::ranges::any_of(made.graphs, [&](const script::FlashGraph& f) { return store->get(b + f.suffix) != nullptr; });
    };
    const std::size_t tries = store->names().size() + 2;
    for (std::size_t n = 2; taken(base); ++n) {
        if (n > tries) return refuse("Goal flash found no free graph name after \"" + std::string(name) + "_" + std::to_string(tries) + "\".");
        base = std::string(name) + "_" + std::to_string(n);
    }

    std::optional<BatchScope> batch;
    if (!c.session().agent_group_open()) batch.emplace(c, label, false);
    if (!relays.empty()) {
        persist::AuthoredCommand kept{std::make_unique<RelayEventsCommand>(c.session(), relays, label),
                                      persist::JournaledCommand{std::string(kRelayEventsKind), {}}};
        if (Status s = c.submit_command(std::move(kept), label); !s.ok()) return diagnostics_of(s);
    }

    GoalFlashMade out{{}, made.status, {}};
    for (const script::StarterWarning& w : made.warnings) out.warnings.push_back(w.code + ": " + w.text);
    for (script::FlashGraph& f : made.graphs) {
        const std::string graph = base + f.suffix;
        persist::AuthoredCommand stored{std::make_unique<script::GraphEditCommand>(store, graph, nullptr,
                                                                                   std::make_shared<const script::AuthoredGraph>(std::move(f.graph)), label),
                                        persist::JournaledCommand{std::string(kGraphEditKind), {}}};
        if (Status s = c.submit_command(std::move(stored), label); !s.ok()) return diagnostics_of(s);
        // made after the previous part is attached, so each part plans its slot against the table as it now stands
        auto attach = script::ScriptAttachCommand::make(c.document(), *host, script::ScriptAttachCommand::Direction::Attach, map, graph,
                                                        store->get(graph)->instance);
        if (!attach.has_value()) return std::vector<Diagnostic>(attach.diagnostics().begin(), attach.diagnostics().end());
        persist::AuthoredCommand attached{std::move(attach.value()), persist::JournaledCommand{"script.attach", {}}};
        if (Status s = c.submit_command(std::move(attached), label); !s.ok()) return diagnostics_of(s);
        out.graphs.push_back(graph);
    }
    if (batch) batch->commit();
    events = std::move(named);
    return out;
}

}  // namespace echo::ui
