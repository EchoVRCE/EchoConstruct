// EditorController::add_kit.
#include <iterator>
#include <ui/finding_text.hpp>
#include <fstream>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/assembler/canvas_stage.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/persistence/project.hpp>
#include <unordered_set>
#include <ui/inspect.hpp>
#include <ui/canvas_rows.hpp>
#include <ui/stock_level_cache.hpp>
#include <ui/controller.hpp>
#include <ui/generated_content.hpp>
#include <ui/game_rules.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_mistakes.hpp>
#include <ui/map_templates.hpp>
#include <ui/screen_catalog.hpp>
#include <ui/session.hpp>
#include <ui/share_files.hpp>
#include <ui/object_names.hpp>
#include <ui/own_piece.hpp>
#include <ui/tube_assembly.hpp>

#include <echo/document-model/kit.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/kit_place.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/kit_closure.hpp>
#include <echo/persistence/kit_insert.hpp>
#include <echo/persistence/resource_copy.hpp>
#include <echo/persistence/stock_kiosks.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo::ui {
namespace {

Status refused(std::string code, std::string message) {
    return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}
template <class T>
Status failed(const Result<T>& r) {
    return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

// The kits folder (its modes folder sits beside it): ECHO_KITS_DIR, the kits generated from the user's game files,
// or a build tree's own copy (ui/generated_content); never the working folder or a checkout. While none is
// available, data/kits beside the executable, which holds only the recipes, so a read names what is missing.
std::filesystem::path kits_dir() {
    if (std::filesystem::path dir = available_kits_dir(); !dir.empty()) return dir;
    return executable_dir() / "data" / "kits";
}

// A kit's source level, imported once per session (§10.5 performance). The Add Button survey calls it from a
// worker; the import runs outside the lock so a kit placed meanwhile is not held behind it.
// Clears DisableComponentOnInit (component_flags bit 0x01) on every component of `actors` that has it set.
Status author_visible_at_start(const model::Document& doc, std::span<const ActorId> actors, std::vector<persist::AuthoredCommand>& parts) {
    constexpr u32 kDisableOnInit = 0x01;
    for (const ActorId id : actors) {
        const model::Actor* a = model::find_actor(doc, id);
        if (a == nullptr) continue;
        for (const model::ComponentInstance& c : a->components) {
            const std::optional<FieldId> flags = codecs::record_field_id(c.system, "component_flags");
            if (!flags) continue;
            const auto held = std::ranges::find(c.fields, *flags, &std::pair<FieldId, model::FieldValue>::first);
            if (held == c.fields.end()) continue;
            const u32* bits = std::get_if<u32>(&held->second.v);
            if (bits == nullptr || (*bits & kDisableOnInit) == 0) continue;
            model::FieldValue next = held->second;
            std::get<u32>(next.v) = *bits & ~kDisableOnInit;
            Result<persist::AuthoredCommand> edit = persist::author_set_field(a->id, a->nodeid, c.system, c.instance_name, *flags,
                                                                              std::move(next), held->second, "Visible at level start");
            if (!edit.has_value()) return failed(edit);
            parts.push_back(std::move(edit.value()));
        }
    }
    return {};
}

// Takes the map maker's changes off `pieces`: their screens show the game's canvas again, and sizes and strengths are
// `stock`'s. Links and table indexes belong to the open level, so they stay.
void restore_stock_look(model::Document& doc, std::span<const ActorId> pieces, const model::Document& stock) {
    for (model::Actor& piece : doc.actors) {
        if (std::ranges::find(pieces, piece.id) == pieces.end()) continue;
        persist::show_stock_canvases(doc, piece);
        const model::Actor* original = model::find_actor_by_nodeid(stock, piece.nodeid);
        if (original == nullptr) continue;
        piece.transform.scale = original->transform.scale;
        for (model::ComponentInstance& c : piece.components) {
            const auto row = std::ranges::find_if(original->components, [&](const model::ComponentInstance& o) { return o.system == c.system && o.instance_name == c.instance_name; });
            if (row == original->components.end()) continue;
            for (auto& [field, value] : c.fields) {
                if (!std::holds_alternative<f32>(value.v)) continue;
                const auto held = std::ranges::find(row->fields, field, &std::pair<FieldId, model::FieldValue>::first);
                if (held != row->fields.end() && std::holds_alternative<f32>(held->second.v)) value.v = held->second.v;
            }
        }
    }
}

struct StockLevels {
    std::map<std::string, std::unique_ptr<importers::LoadedLevel>> by_key;
    std::mutex                                                     mutex;
};

StockLevels& stock_levels() {
    static StockLevels levels;
    return levels;
}

std::string stock_level_key(const std::filesystem::path& corpus, const std::string& level) { return echo::path_utf8(corpus) + "|" + level; }

}  // namespace

const model::Document* kit_source_if_read(const std::filesystem::path& corpus, const std::string& level) {
    StockLevels& levels = stock_levels();
    const std::lock_guard lock(levels.mutex);
    const auto it = levels.by_key.find(stock_level_key(corpus, level));
    return it != levels.by_key.end() ? &it->second->doc : nullptr;
}

const model::Document* kit_source(const std::filesystem::path& corpus, const std::string& level, Status& status) {
    if (const model::Document* read = kit_source_if_read(corpus, level)) return read;
    Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus, level);
    if (!loaded.has_value()) {
        status = failed(loaded);
        return nullptr;
    }
    StockLevels& levels = stock_levels();
    const std::lock_guard lock(levels.mutex);
    return &levels.by_key.emplace(stock_level_key(corpus, level), std::move(loaded.value())).first->second->doc;   // keeps a racing load's copy
}

namespace {

// Only the kits asked for must read: a damaged file elsewhere in the folder makes its own kit unavailable, not
// these. A file that fails to read is matched by its name, which read_kits requires to be the kit's key.
void read_kit_files(const std::filesystem::path& dir, std::span<const std::string> keys,
                                              std::vector<kits::Kit>& found, Status& status) {
    std::vector<Result<kits::Kit>> all = kits::read_kits(dir);
    if (kit_ui_mutant() == KitUiMutant::UnreadKitBlocksAll) {
        for (const Result<kits::Kit>& k : all) {
            if (!k.has_value()) {
                status = failed(k);
                return;
            }
        }
    }
    const auto names = [](const Result<kits::Kit>& k, const std::string& key) {
        if (k.has_value()) return k.value().key == key;
        if (k.diagnostics().empty()) return false;
        const Diagnostic& why = k.diagnostics().front();
        return why.code == "KIT.GRAMMAR.NO_FOLDER" || echo::path_utf8(echo::path_from_utf8(why.subject).stem()) == key;
    };
    for (const std::string& key : keys) {
        const auto it = std::find_if(all.begin(), all.end(), [&](const Result<kits::Kit>& k) { return names(k, key); });
        if (it == all.end()) {
            status = refused("KIT.UNKNOWN", "There is no piece named " + key + ".");
            return;
        }
        if (!it->has_value()) {
            const Diagnostic& why = it->diagnostics().front();
            status = why.code == "KIT.GRAMMAR.NO_FOLDER"
                         ? failed(*it)
                         : refused(why.code, "The piece " + key + " cannot be placed because its file no longer reads. " + why.message);
            return;
        }
        found.push_back(it->value());
    }
}

// The kit's insertion authored against `doc`. Missing only lands the kit where the level's own pieces of it
// stand (persist::held_content_at), so the missing ones come back beside them. Otherwise, K-14: a kit that
// needs another kit lands where that kit stands: its latest instance (kit_landing), else the content a stock
// level holds without one (persist::required_kit_at); the needed kits ride in KitData::required for the same
// presence rule.
Result<persist::KitPlan> plan_kit(const EditorSession& session, const model::Document& doc,
                                  const std::optional<std::string>& parent_level, const kits::Kit& kit,
                                  const persist::KitData& kit_data, const Trs& at, persist::KitFill fill,
                                  std::span<const kits::CarriedSourceRow> carried) {
    const auto refusal = [](const auto& s) { return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()); };
    Status status;
    const KitLanding landing = kit_landing(kit, doc, at);
    Trs place = landing.at;
    std::optional<persist::KitData> with_required;
    if (!kit.requires_kits.empty()) {
        std::vector<kits::Kit> required;
        read_kit_files(kits_dir(), kit.requires_kits, required, status);
        if (!status.ok()) return refusal(status);
        with_required = kit_data;
        for (kits::Kit& r : required) {
            const model::Document* required_source = kit_source(session.corpus(), r.source, status);
            if (required_source == nullptr) return refusal(status);
            if (landing.follows.empty() && !stands_alone(kit)) {
                Result<std::optional<Trs>> stands = persist::required_kit_at(doc, r, *required_source);
                if (!stands.has_value()) return refusal(stands);
                if (stands.value()) place = *stands.value();
            }
            with_required->required.push_back({std::move(r), required_source});
        }
    }
    const model::Document* source = kit_source(session.corpus(), kit.source, status);
    if (source == nullptr) return refusal(status);
    persist::KitData data = with_required ? std::move(*with_required) : kit_data;
    if (fill == persist::KitFill::MissingOnly) {
        Result<std::optional<Trs>> held_at = persist::held_content_at(doc, kit, *source);
        if (!held_at.has_value()) return refusal(held_at);
        if (held_at.value()) place = *held_at.value();
        Result<persist::ModeChecklist> checklist = persist::load_mode_checklist(kits_dir());
        if (!checklist.has_value()) return refusal(checklist);
        data.level_roles = persist::counted_roles(checklist.value(), kit.key, doc, carried);
        data.source_roles = persist::counted_roles(checklist.value(), kit.key, *source, {});
    }
    if (const std::shared_ptr<script::GraphStore>& graphs = session.graphs()) {
        for (const std::string& name : graphs->names()) {
            if (const Result<keys::MapScopedKey> key = script::script_asset_key(doc.export_name, name); key.has_value()) {
                data.authored_scripts.emplace(static_cast<u64>(key.value().hash), name);
            }
        }
    }
    const auto add = [&](const kits::Kit& entering) {
        return persist::author_add_kit(doc, entering, *source, place, fill, doc.export_name, parent_level.value_or(""), data);
    };
    if (kit.key != tubes::kOneTubeKit || fill == persist::KitFill::MissingOnly) return add(kit);
    const Result<kits::Kit> tube = tubes::one_more_tube(tubes::load_tube_data(EditorController::data_folder_with("objects")), kit, doc, *source);
    return tube.has_value() ? add(tube.value()) : Result<persist::KitPlan>(refusal(tube));
}

}  // namespace

bool nothing_is_missing(const EditorController& c, std::span<const std::string> keys) {
    std::vector<kits::Kit> kits;
    Status                 status;
    read_kit_files(kits_dir(), keys, kits, status);
    const Result<persist::KitData> data = persist::read_kit_data(kits_dir());
    if (!status.ok() || !data.has_value()) return false;
    const std::optional<std::string> parent_level = c.session().settings().parent_level_name;
    return std::ranges::all_of(kits, [&](const kits::Kit& kit) {
        const Result<persist::KitPlan> plan =
            plan_kit(c.session(), c.document(), parent_level, kit, data.value(), kit.anchor, persist::KitFill::MissingOnly, c.carried_rows());
        return !plan.has_value() && plan.diagnostics().front().code == "KIT.NOTHING_TO_ADD";
    });
}

std::filesystem::path EditorController::kits_directory() { return kits_dir(); }

std::filesystem::path EditorController::data_folder_with(std::string_view folder) {
    std::error_code       ec;
    std::filesystem::path beside_kits = kits_dir().parent_path();
    return std::filesystem::is_directory(beside_kits / folder, ec) ? beside_kits : executable_dir() / "data";
}

std::vector<std::string> EditorController::donor_level_names() const {
    const kits::KitMode mode = validation().mode() == model::LevelMode::Arena    ? kits::KitMode::Arena
                               : validation().mode() == model::LevelMode::Combat ? kits::KitMode::Combat
                                                                                 : kits::KitMode::Social;
    std::vector<std::string> names;
    const auto add = [&names](const std::string& name) {
        if (!name.empty() && std::ranges::find(names, name) == names.end()) names.push_back(name);
    };
    add(session_.settings().level_name);
    std::vector<kits::Kit> kits;
    for (Result<kits::Kit>& k : kits::read_kits(kits_dir())) {
        if (k.has_value()) kits.push_back(std::move(k.value()));
    }
    for (const kits::Kit& k : kits) {
        if (k.mode == mode) add(k.source);
    }
    for (const kits::Kit& k : kits) add(k.source);
    for (const StockLevelEntry& level : enumerate_stock_levels(session_.corpus(), session_.names())) add(level.name);
    std::erase(names, document().export_name);
    return names;
}

const model::Document* EditorController::donor_level(const std::string& name) const {
    if (session_.corpus().empty()) return nullptr;
    Status ignored;   // a level that will not import is skipped; the caller tries the next
    return kit_source(session_.corpus(), name, ignored);
}

Status EditorController::add_kit(std::string_view key, const Trs& at, persist::KitFill fill) {
    const std::string one(key);
    return add_kits(std::span(&one, 1), at, fill);
}

Status EditorController::add_kits(std::span<const std::string> keys, const Trs& at, persist::KitFill fill, bool bring_required) {
    if (!session_.is_open()) return refused("KIT.NO_LEVEL", "Open a map before adding a piece.");
    const std::filesystem::path dir = kits_dir();
    std::vector<kits::Kit> group;
    Status status;
    read_kit_files(dir, keys, group, status);
    if (!status.ok()) return status;
    Result<persist::KitData> data = persist::read_kit_data(dir);
    if (!data.has_value()) return failed(data);
    return add_kits(group, data.value(), at, fill, bring_required);
}

Status EditorController::follow_minted_members(std::span<const std::string> keys) {
    if (!session_.is_open()) return refused("KIT.NO_LEVEL", "Open a map before adding a piece.");
    std::vector<kits::Kit> group;
    Status status;
    read_kit_files(kits_dir(), keys, group, status);
    if (!status.ok()) return status;
    std::vector<const model::Document*> sources;
    for (const kits::Kit& kit : group) {
        const model::Document* source = kit_source(session_.corpus(), kit.source, status);
        if (source == nullptr) return status;
        sources.push_back(source);
    }
    Result<std::optional<persist::AuthoredCommand>> follow = persist::author_follow_minted_members(document(), group, sources);
    if (!follow.has_value()) return failed(follow);
    if (!follow.value()) return Status{};
    return apply_authored(Result<persist::AuthoredCommand>(std::move(*follow.value())), "script names of kit pieces");
}

Status EditorController::add_kit(const kits::Kit& kit, const persist::KitData& kit_data, const Trs& at, persist::KitFill fill) {
    return add_kits(std::span(&kit, 1), kit_data, at, fill);
}

// K8 (approved ownership exception, FS_SEAMS1 section 10): several kits as ONE undo entry, for "Add
// Combat too". Each kit's plan is authored against the document after the kits before it, which are
// applied to a throwaway copy, never to the session: a refusal part-way leaves the document, undo
// and redo exactly as they were. A plan authored against the copy reaches the live document through
// rebind_into, the same re-hosting a reopened journal uses.
// A kit that needs what another kit holds brings that kit along, the way an import brings what it depends on.
// Each round puts one kit the chain did not hold ahead of the kit that needs it, so the rounds end; a needed kit
// whose file cannot be read leaves the KIT.REQUIRES refusal standing (the shelf's Add first offer remains for it).
Status EditorController::add_kits(std::span<const kits::Kit> group, const persist::KitData& kit_data, const Trs& at,
                                  persist::KitFill fill, bool bring_required) {
    std::vector<kits::Kit> chain(group.begin(), group.end());
    std::vector<Diagnostic> brought;
    Trs chain_at = at;
    const auto title = [](const kits::Kit& k) { return k.title.empty() ? k.key : k.title; };
    for (;;) {
        Status status = add_kits_once(chain, kit_data, chain_at, fill);
        const auto needs = std::ranges::find_if(status.diagnostics(), [](const Diagnostic& d) { return d.code == "KIT.REQUIRES"; });
        if (status.ok() || needs == status.diagnostics().end() || !bring_required || kit_ui_mutant() == KitUiMutant::NoAutoRequires) {
            if (status.ok()) {
                for (Diagnostic& d : brought) status.add(std::move(d));
            }
            return status;
        }
        const std::string required = needs->subject;
        if (std::ranges::any_of(chain, [&](const kits::Kit& k) { return k.key == required; })) return status;
        std::vector<kits::Kit> found;
        Status unread;
        read_kit_files(kits_dir(), std::span(&required, 1), found, unread);
        if (!unread.ok() || found.empty()) return status;
        auto needer = std::ranges::find_if(chain, [&](const kits::Kit& k) { return std::ranges::find(k.requires_kits, required) != k.requires_kits.end(); });
        if (needer == chain.end()) needer = chain.begin();
        brought.push_back({Severity::Info, "KIT.REQUIRES.ADDED", "Also added the " + title(found.front()) + " kit: the " + title(*needer)
                           + " piece needs what it holds, and this level did not have it.", required, std::nullopt});
        // The first kit decides where the group lands; a needed kit put first lands as the shelf drops it at the same point.
        if (needer == chain.begin()) {
            chain_at = found.front().anchor;
            chain_at.pos = at.pos;
        }
        chain.insert(needer, std::move(found.front()));
    }
}

Status EditorController::add_kits_once(std::span<const kits::Kit> group, const persist::KitData& kit_data, const Trs& at,
                                       persist::KitFill fill) {
    if (!session_.is_open()) return refused("KIT.NO_LEVEL", "Open a map before adding a piece.");
    if (group.empty()) return refused("KIT.UNKNOWN", "No piece was named.");

    Status status;
    std::vector<persist::AuthoredCommand> parts;
    std::optional<model::Document> scratch;
    std::optional<model::CommandStack> scratch_stack;
    std::optional<std::string> parent_level = session_.settings().parent_level_name;
    std::vector<Diagnostic> nothing_to_add;
    std::vector<std::string> added_titles;
    std::size_t live_staged = 0;   // only the StagesLive must-fail arm stages on the session
    const auto unstage_live = [&] {
        for (; live_staged > 0; --live_staged) session_.undo();
    };
    // Each actor a staged kit added to the copy (its id there, nodeid, kit): the live run must give it the same id.
    std::unordered_set<u32> level_ids;
    std::unordered_map<u32, std::pair<u64, std::size_t>> staged_actors;
    const auto stage = [&](std::unique_ptr<model::Command> command, std::size_t kit) {
        scratch_stack->clear_diagnostics();
        scratch_stack->apply(std::move(command));
        for (const model::Actor& a : scratch->actors) {
            if (!level_ids.contains(static_cast<u32>(a.id))) staged_actors.try_emplace(static_cast<u32>(a.id), static_cast<u64>(a.nodeid), kit);
        }
        return Status(std::vector<Diagnostic>(scratch_stack->diagnostics().begin(), scratch_stack->diagnostics().end()));
    };
    for (std::size_t i = 0; i < group.size(); ++i) {
        const bool               last = i + 1 == group.size();
        persist::KitData data = kit_data;
        data.co_loaded_shape_keys = co_loaded_shape_keys(parent_level.value_or(""));
        for (const auto& [id, staged] : staged_actors) data.staged_actor_ids.insert(id);
        Result<persist::KitPlan> plan = plan_kit(session_, scratch ? *scratch : document(), parent_level, group[i], data, at, fill, carried_rows_);
        // Missing only on several kits passes over one the level already holds whole; the others still come in.
        const bool held_whole = fill == persist::KitFill::MissingOnly && group.size() > 1 && !plan.has_value()
            && plan.diagnostics().size() == 1 && plan.diagnostics().front().code == "KIT.NOTHING_TO_ADD";
        if (held_whole) {
            nothing_to_add.push_back(plan.diagnostics().front());
            continue;
        }
        if (!plan.has_value()) {
            unstage_live();
            for (const Diagnostic& d : plan.diagnostics()) status.add(d);
            return status;
        }
        for (const Diagnostic& d : plan.value().notes) status.add(d);
        persist::AuthoredCommand part = std::move(plan.value().cmd);
        Status staged;
        if (scratch) {
            // Authored against the copy, so it is staged there and its journal entry is re-hosted on
            // the live document (actors are named by nodeid and resolved when the command runs).
            Result<persist::AuthoredCommand> rehosted = persist::rebind_into(part.entry, document());
            if (!rehosted.has_value()) {
                unstage_live();
                return failed(rehosted);
            }
            if (!last) staged = stage(std::move(part.command), i);
            part = std::move(rehosted.value());
        } else if (!last) {
            scratch.emplace(document());
            scratch_stack.emplace(*scratch);
            if (kit_ui_mutant() != KitUiMutant::ScratchOwnIds) scratch_stack->continue_ids_from(session_.commands());
            for (const model::Actor& a : scratch->actors) level_ids.insert(static_cast<u32>(a.id));
            Result<persist::KitPlan> staging = plan_kit(session_, *scratch, parent_level, group[i], data, at, fill, carried_rows_);
            staged = staging.has_value() ? stage(std::move(staging.value().cmd.command), i) : failed(staging);
        }
        if (!staged.ok()) {
            unstage_live();
            for (const Diagnostic& d : staged.diagnostics()) status.add(d);
            return status;
        }
        if (!last && kit_ui_mutant() == KitUiMutant::StagesLive) {
            Result<persist::KitPlan> live = plan_kit(session_, document(), session_.settings().parent_level_name, group[i], data, at, fill, carried_rows_);
            if (live.has_value() && apply_to_session(Result<persist::AuthoredCommand>(std::move(live.value().cmd))).ok()) ++live_staged;
        }
        if (std::optional<std::optional<std::string>> next = persist::parent_level_after(std::span(&part.entry, 1), false))
            parent_level = std::move(*next);
        parts.push_back(std::move(part));
        added_titles.push_back(group[i].title.empty() ? group[i].key : group[i].title);
    }
    unstage_live();
    if (parts.empty()) {
        for (const Diagnostic& d : nothing_to_add) status.add(d);
        return status;
    }
    for (Diagnostic d : nothing_to_add) {
        d.severity = Severity::Info;
        status.add(std::move(d));
    }

    std::string label = "Add ";
    for (std::size_t i = 0; i < added_titles.size(); ++i) {
        if (i > 0) label += i + 1 == added_titles.size() ? " and " : ", ";
        label += added_titles[i];
    }
    Result<persist::AuthoredCommand> authored = parts.size() == 1
        ? Result<persist::AuthoredCommand>(std::move(parts.front()))
        : persist::author_compound(std::move(parts), label);
    const bool        objective = std::ranges::any_of(group, [](const kits::Kit& kit) { return !submode_of_kit(kit.key).empty(); });
    const CommandId   step = objective ? CommandId{0x8000'0000'0000'0000ull | ++paste_serial_} : CommandId{};
    const std::size_t depth_before = session_.commands().undo_depth();
    // The objective's rules follow as edits of their own; one Undo takes back the piece and all of them.
    std::optional<BatchScope> whole;
    if (objective) whole.emplace(*this, label, false);
    const Status applied = apply_grouped(std::move(authored), step, label, "add kit");
    // The parts after the first were planned on the copy; an actor there under one id and here under another
    // means a later kit's edit landed on the wrong object, so the whole gesture is taken back.
    std::unordered_map<u64, u32> live_ids;
    std::unordered_map<u32, u64> live_nodeids;
    if (!staged_actors.empty()) {
        for (const model::Actor& a : document().actors) {
            live_ids.emplace(static_cast<u64>(a.nodeid), static_cast<u32>(a.id));
            live_nodeids.emplace(static_cast<u32>(a.id), static_cast<u64>(a.nodeid));
        }
    }
    for (const auto& [id, staged] : staged_actors) {
        const auto by_nodeid = live_ids.find(staged.first);
        const auto by_id = live_nodeids.find(id);
        const bool moved = by_nodeid != live_ids.end() && by_nodeid->second != id;
        const bool taken = by_id != live_nodeids.end() && by_id->second != staged.first;
        if (!moved && !taken) continue;
        if (whole) {
            whole->rollback();
        } else if (session_.commands().undo_depth() > depth_before) {
            session_.undo();
            session_.discard_redo();
        }
        if (!hold_publish_) publish_changes();
        const kits::Kit& kit = group[staged.second];
        const std::string landed = moved ? "came in as object " + std::to_string(by_nodeid->second) : "found that id held by another object";
        Status drifted = refused("KIT.ID_DRIFT", "Nothing was added: an object of " + (kit.title.empty() ? kit.key : kit.title)
                                 + " was planned as object " + std::to_string(id) + " but " + landed
                                 + ", so the kits after it would have edited the wrong objects.");
        for (const Diagnostic& d : applied.diagnostics()) drifted.add(d);
        return drifted;
    }
    for (const Diagnostic& d : applied.diagnostics()) status.add(d);
    if (!applied.ok()) return status;
    if (whole) {
        const Status rules = take_objective_rules(*this, label, step);
        for (Diagnostic d : rules.diagnostics()) {
            if (!rules.ok()) d.severity = Severity::Warning;
            status.add(std::move(d));
        }
        whole->commit();
    }

    for (const persist::SystemRuns& runs : persist::component_runs(document())) {
        if (runs.runs <= 32) continue;
        status.add({Severity::Warning, "KIT.RUNS", "A component system now has " + std::to_string(runs.runs)
                    + " separate runs of live objects; the level may load slowly.", {}, {}});
        break;
    }
    return status;
}

Result<std::vector<persist::StockKiosk>> EditorController::stock_kiosks(const std::filesystem::path& roster) const {
    Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (!entries.has_value()) return std::vector<Diagnostic>(entries.diagnostics().begin(), entries.diagnostics().end());
    std::vector<std::string> names;
    for (const persist::RosterEntry& e : entries.value()) names.push_back(e.name);
    return persist::read_stock_kiosks(executable_dir() / "data" / "ui" / "kiosk_wiring.tsv", names);
}

Result<std::vector<persist::LibraryKiosk>> EditorController::library_kiosks(const std::filesystem::path& roster) const {
    Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (!entries.has_value()) return std::vector<Diagnostic>(entries.diagnostics().begin(), entries.diagnostics().end());
    std::vector<std::string> names;
    for (const persist::RosterEntry& e : entries.value()) names.push_back(e.name);
    return persist::read_library_kiosks(executable_dir() / "data" / "ui" / "library_kiosks.tsv", names);
}

Status EditorController::add_library_kiosk(const persist::LibraryKiosk& kiosk, const Trs& at) {
    if (!kiosk.picture) return add_stock_kiosk(kiosk.kiosk, at);
    Status status;
    const model::Document* source = kit_source(session_.corpus(), kiosk.kiosk.level, status);
    if (source == nullptr) return status;
    Result<kits::Kit> kit = persist::kiosk_picture_kit(*source, kiosk.kiosk);
    return kit.has_value() ? add_kit_shown_at_start(kit.value(), at) : failed(kit);
}

Status EditorController::add_stock_kiosk(const persist::StockKiosk& kiosk, const Trs& at) {
    Status status;
    const model::Document* source = kit_source(session_.corpus(), kiosk.level, status);
    if (source == nullptr) return status;
    Result<kits::Kit> kit = persist::working_kiosk_kit(*source, kiosk);
    if (!kit.has_value()) return failed(kit);
    Result<persist::KitData> data = persist::read_kit_data(kits_dir());
    if (!data.has_value()) return failed(data);
    return add_kit(kit.value(), data.value(), at, persist::KitFill::All);
}

Result<std::vector<persist::StockKiosk>> EditorController::stock_button_templates(const std::filesystem::path& roster) const {
    Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
    if (!entries.has_value()) return std::vector<Diagnostic>(entries.diagnostics().begin(), entries.diagnostics().end());
    std::vector<std::string> names;
    for (const persist::RosterEntry& e : entries.value()) names.push_back(e.name);
    return persist::read_stock_button_templates(executable_dir() / "data" / "ui" / "kiosk_wiring.tsv", names);
}

Result<persist::StockButtonPick> EditorController::survey_stock_buttons(const std::filesystem::path& corpus,
                                                                        std::span<const persist::StockKiosk> templates,
                                                                        Status& skipped) {
    Status unread;
    std::unordered_map<std::string, const model::Document*> levels;   // kit_source caches what it loads
    for (const persist::StockKiosk& button : templates) {
        if (levels.contains(button.level)) continue;
        if (levels.size() >= persist::kButtonSurveyLevels) break;
        Status loading;
        levels[button.level] = kit_source(corpus, button.level, loading);
        if (levels[button.level] != nullptr) continue;
        unread = loading;
        for (const Diagnostic& d : loading.diagnostics()) {
            skipped.add(Diagnostic{Severity::Warning, d.code,
                                   "Add Button skipped the stock level " + button.level + ", which did not load: " + d.message,
                                   button.level, {}});
        }
    }
    Result<persist::StockButtonPick> pick = persist::pick_stock_button(templates, [&](const std::string& level) {
        const auto found = levels.find(level);
        return found == levels.end() ? nullptr : found->second;
    });
    if (!pick.has_value() && !unread.ok()) return std::vector<Diagnostic>(unread.diagnostics().begin(), unread.diagnostics().end());
    return pick;
}

Status EditorController::add_stock_button(const persist::StockButtonPick& pick, const Trs& at) {
    Status status;
    const model::Document* source = kit_source(session_.corpus(), pick.button.level, status);
    if (source == nullptr) return status;
    Result<kits::Kit> kit = persist::stock_button_kit(*source, pick.button);
    if (!kit.has_value()) return failed(kit);
    Result<persist::KitData> data = persist::read_kit_data(kits_dir());
    if (!data.has_value()) return failed(data);
    return add_kit(kit.value(), data.value(), at, persist::KitFill::All);
}

Result<persist::StockButtonPick> EditorController::survey_stock_screens(const std::filesystem::path& corpus,
                                                                        std::span<const persist::StockKiosk> kiosks,
                                                                        const std::filesystem::path& roster, Status& skipped) {
    // Only a screen with a pointer interface takes presses, and the first kiosk levels may hold none (their kiosks
    // are physical buttons) or only screens a copy cannot carry, so the survey reads on through the roster until
    // that many levels hold one and a pick exists.
    const auto holds_pressable_screen = [](const model::Document& d) {
        return std::ranges::any_of(d.actors, [](const model::Actor& a) {
            return persist::actor_shown_canvas(a) != 0 && codecs::actor_takes_button_presses(a);
        });
    };
    std::vector<std::string> order;
    for (const persist::StockKiosk& k : kiosks) {
        if (std::ranges::find(order, k.level) == order.end()) order.push_back(k.level);
    }
    const std::size_t kiosk_levels = order.size();
    if (Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster); entries.has_value()) {
        for (const persist::RosterEntry& e : entries.value()) {
            if (std::ranges::find(order, e.name) == order.end()) order.push_back(e.name);
        }
    }
    Result<persist::KitData> data = persist::read_kit_data(kits_dir());
    if (!data.has_value()) return std::vector<Diagnostic>(data.diagnostics().begin(), data.diagnostics().end());
    const std::map<u64, std::filesystem::path> canvases = canvas_files(corpus);
    std::vector<std::string> names;
    std::unordered_map<std::string, const model::Document*> levels;
    std::size_t pressable_levels = 0;
    Result<persist::StockButtonPick> pick =
        std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "SCREEN.NONE", "The roster lists no stock level to survey.", {}, {}}};
    for (std::size_t i = 0; i < order.size(); ++i) {
        const std::string& name = order[i];
        Status loading;
        const model::Document* level = kit_source(corpus, name, loading);
        levels[name] = level;
        names.push_back(name);
        for (const Diagnostic& d : loading.diagnostics()) {
            skipped.add(Diagnostic{Severity::Warning, d.code,
                                   "New screen skipped the stock level " + name + ", which did not load: " + d.message, name, {}});
        }
        const bool pressable = level != nullptr && holds_pressable_screen(*level);
        pressable_levels += pressable ? 1 : 0;
        // Past the kiosk levels every pressable level is worth a try, since those may be few.
        const bool enough = pressable_levels >= persist::kButtonSurveyLevels || i + 1 >= kiosk_levels;
        if (i + 1 < order.size() && !(pressable && enough)) continue;
        pick = persist::pick_stock_screen(
            names,
            [&](const std::string& wanted) {
                const auto found = levels.find(wanted);
                return found == levels.end() ? nullptr : found->second;
            },
            [&](u64 canvas) {
                const auto file = canvases.find(canvas);
                if (file == canvases.end()) return false;
                std::ifstream in(file->second, std::ios::binary);
                const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
                const Result<codecs::CanvasDoc> doc = codecs::decode_canvas(bytes);
                return doc.ok() && doc.value().framing_proven;
            },
            data.value().frames);
        if (pick.has_value()) return pick;
    }
    return pick;
}

Result<std::vector<persist::StockButtonPick>> EditorController::find_library_screen(const std::filesystem::path& corpus, u64 canvas,
                                                                                    std::span<const std::string> levels, Status& skipped) {
    std::vector<persist::StockButtonPick> donors;
    const std::string id = shown_symbol(canvas);
    std::size_t listing = 0, not_insertable = 0;
    std::string why;
    // ECHO_LIBRARY_ANY_ROW=1: screen_library_wrong_donor's must-fail takes any canvas actor of a listing level.
    std::size_t any_row = 0;
    const bool  mutant_any_row = getenv_s(&any_row, nullptr, 0, "ECHO_LIBRARY_ANY_ROW") == 0 && any_row != 0;
    for (const std::string& level : levels) {
        if (donors.size() >= kLibraryDonors) break;
        const std::vector<u64> names = level_archive_names(corpus, level);
        if (std::find(names.begin(), names.end(), canvas) == names.end()) continue;
        ++listing;
        Status loading;
        const model::Document* source = kit_source(corpus, level, loading);
        if (source == nullptr) {
            for (const Diagnostic& d : loading.diagnostics())
                skipped.add(Diagnostic{Severity::Warning, d.code, "Add to this level skipped " + level + ", which did not load: " + d.message, level, {}});
            continue;
        }
        // World screens first: they stand in the level by themselves, where an override page needs its receiver.
        std::vector<const CanvasRow*> candidates;
        const CanvasRowSet rows = canvas_rows(*source);
        for (const CanvasRow& row : rows.rows)
            if ((row.canvas == canvas || mutant_any_row) && row.duplicate_of == CanvasRow::kNone) candidates.push_back(&row);
        std::stable_partition(candidates.begin(), candidates.end(), [](const CanvasRow* r) { return r->mode != CanvasMode::Override; });
        std::unordered_set<u32> tried;
        for (const CanvasRow* row : candidates) {
            if (donors.size() >= kLibraryDonors) break;
            if (!tried.insert(static_cast<u32>(row->actor)).second) continue;
            const model::Actor* actor = model::find_actor(*source, row->actor);
            if (actor == nullptr) continue;
            persist::StockKiosk donor{level, static_cast<u64>(actor->nodeid), 0, "screen " + std::string(id) + " (" + persistence::shown_actor_name(actor->name) + ", " + level + ")", {}};
            Result<kits::Kit> kit = persist::stock_kiosk_kit(*source, donor);
            if (!kit.has_value()) {
                ++not_insertable;
                if (why.empty() && !kit.diagnostics().empty()) why = kit.diagnostics().front().message;
                continue;
            }
            donors.push_back(persist::StockButtonPick{std::move(donor), 1, 1, false});
        }
    }
    if (!donors.empty()) return donors;
    const std::string message =
        listing == 0 ? "Nothing was added: no level in your roster loads the screen " + std::string(id) + " (a menu-only screen is never placed in a level)."
                     : "Nothing was added: the screen " + std::string(id) + " is on " + std::to_string(listing) + " level(s), but none of its " +
                           std::to_string(not_insertable) + " object(s) can be copied by itself. " + why;
    return std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "SCREEN.LIBRARY_NO_DONOR", message, {}, {}}};
}

Status EditorController::add_library_screen(std::span<const persist::StockButtonPick> donors, const Trs& at, bool visible_at_start) {
    if (donors.empty()) return refused("SCREEN.LIBRARY_NO_DONOR", "Nothing was added: no stock level holds this screen.");
    Status first;
    for (std::size_t i = 0; i < donors.size(); ++i) {
        Status added = add_stock_screen(donors[i], at, visible_at_start);
        if (added.ok()) return added;
        if (i == 0) first = std::move(added);
    }
    const std::string why = first.diagnostics().empty() ? std::string() : " The first (" + donors.front().button.title + "): " + first.diagnostics().front().message;
    return refused("SCREEN.LIBRARY_NOT_INSERTABLE",
                   "Nothing was added: none of the " + std::to_string(donors.size()) + " stock objects showing this screen can be placed here." + why);
}

Status EditorController::add_stock_screen(const persist::StockButtonPick& pick, const Trs& at, bool visible_at_start) {
    Status status;
    const model::Document* source = kit_source(session_.corpus(), pick.button.level, status);
    if (source == nullptr) return status;
    if (session_.is_open()) {
        if (const model::Actor* held = model::find_actor_by_nodeid(document(), static_cast<ActorNameHash>(pick.button.actor))) {
            return copy_screen(held->id, at, visible_at_start, source);
        }
    }
    Result<kits::Kit> kit = persist::stock_kiosk_kit(*source, pick.button);
    if (!kit.has_value()) {
        const std::string why = kit.diagnostics().empty() ? std::string("its piece did not build.") : kit.diagnostics().front().message;
        return refused("KIT.SCREEN_NOT_INSERTABLE", "Nothing was added: the stock " + pick.button.title + " on "
                       + pick.button.level + " cannot be copied. " + why);
    }
    if (visible_at_start) return add_kit_shown_at_start(kit.value(), at);
    Result<persist::KitData> data = persist::read_kit_data(kits_dir());
    if (!data.has_value()) return failed(data);
    return add_kit(kit.value(), data.value(), at, persist::KitFill::All);
}

Status EditorController::add_kit_shown_at_start(const kits::Kit& kit, const Trs& at) {
    Result<persist::KitData> data = persist::read_kit_data(kits_dir());
    if (!data.has_value()) return failed(data);
    const std::size_t before = document().actors.size();
    Status added = add_kit(kit, data.value(), at, persist::KitFill::All);
    if (!added.ok()) return added;
    std::vector<ActorId> copies;
    for (std::size_t i = before; i < document().actors.size(); ++i) copies.push_back(document().actors[i].id);
    const Status shown = show_at_level_start(copies);
    for (const Diagnostic& d : shown.diagnostics()) added.add(d);
    return added;
}

Status EditorController::show_at_level_start(std::span<const ActorId> actors) {
    std::vector<persist::AuthoredCommand> parts;
    if (Status s = author_visible_at_start(document(), actors, parts); !s.ok() || parts.empty()) return s;
    return apply_authored(persist::author_compound(std::move(parts), "Visible at level start"), "visible at level start");
}

Status EditorController::copy_screen(ActorId screen, const Trs& at, bool visible_at_start, const model::Document* stock) {
    if (!session_.is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (!ops_.duplicate) return refused("UI.EDIT.UNAVAILABLE", "Duplicate is not available in this build.");
    const model::Document& doc = document();
    const model::Actor* donor = model::find_actor(doc, screen);
    if (donor == nullptr) return refused("UI.EDIT.STALE", "The screen to copy is no longer in the level.");
    const persist::StockKiosk listed{{}, static_cast<u64>(donor->nodeid), 0, persistence::shown_actor_name(donor->name), {}};
    Result<kits::Kit> kit = persist::stock_kiosk_kit(doc, listed);
    if (!kit.has_value()) {
        const std::string why = kit.diagnostics().empty() ? std::string("its piece did not build.") : kit.diagnostics().front().message;
        return refused("KIT.SCREEN_NOT_INSERTABLE", "Nothing was added: this screen cannot be copied. " + why);
    }
    std::vector<ActorId> pieces;
    for (const kits::Member& m : kit.value().members) {
        const model::Actor* a = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(m.nodeid));
        if (a == nullptr) return refused("KIT.SCREEN_NOT_INSERTABLE", "Nothing was added: a piece of the screen is not in the level.");
        pieces.push_back(a->id);
    }

    // The copies' ids and names come from applying the duplicate to a scratch copy whose stack issues the live
    // stack's next ids; the same command authored again on the same document makes the same copies in the real one.
    model::Document scratch = doc;
    if (stock != nullptr) restore_stock_look(scratch, pieces, *stock);
    Result<persist::AuthoredCommand> probe = ops_.duplicate(scratch, pieces);
    Result<persist::AuthoredCommand> copy = ops_.duplicate(scratch, pieces);
    if (!probe.has_value()) return failed(probe);
    if (!copy.has_value()) return failed(copy);
    const std::size_t before = scratch.actors.size();
    {
        model::CommandStack stack(scratch);
        stack.continue_ids_from(session_.commands());
        stack.apply(std::move(probe.value().command));
    }
    std::vector<ActorId> copies;
    std::unordered_set<u32> copy_ids;
    for (std::size_t i = before; i < scratch.actors.size(); ++i) {
        copies.push_back(scratch.actors[i].id);
        copy_ids.insert(static_cast<u32>(scratch.actors[i].id));
    }
    // The screen's copy: the one top-level copy standing where the screen stands, with the screen's components.
    const auto same_parts = [&](const model::Actor& a) {
        return std::ranges::equal(a.components, donor->components, {}, &model::ComponentInstance::system, &model::ComponentInstance::system);
    };
    const auto same_place = [&](const Trs& t) {
        const Trs& d = donor->transform;
        return t.pos.x == d.pos.x && t.pos.y == d.pos.y && t.pos.z == d.pos.z && t.rot.x == d.rot.x && t.rot.y == d.rot.y
               && t.rot.z == d.rot.z && t.rot.w == d.rot.w;
    };
    const model::Actor* root = nullptr;
    for (std::size_t i = before; i < scratch.actors.size(); ++i) {
        const model::Actor& a = scratch.actors[i];
        if (a.parent && copy_ids.contains(static_cast<u32>(*a.parent))) continue;
        if (a.parent != donor->parent || !same_parts(a) || !same_place(a.transform)) continue;
        if (root != nullptr) return refused("KIT.SCREEN_NOT_INSERTABLE", "Nothing was added: two copies look like the screen itself.");
        root = &a;
    }
    if (root == nullptr) return refused("KIT.SCREEN_NOT_INSERTABLE", "Nothing was added: the screen's copy was not found among the copies.");

    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(copy.value()));
    Trs placed = at;
    placed.scale = root->transform.scale;
    Result<persist::AuthoredCommand> move = persist::author_set_transform(root->id, root->nodeid, placed, root->transform);
    if (!move.has_value()) return failed(move);
    parts.push_back(std::move(move.value()));
    const inspect::ActorMove follow{root->id, root->transform, placed};
    inspect::add_transform_dependents(scratch, std::span<const inspect::ActorMove>(&follow, 1), parts);
    if (visible_at_start) {
        if (Status s = author_visible_at_start(scratch, copies, parts); !s.ok()) return s;
    }
    Status status = apply_authored(persist::author_compound(std::move(parts), "Another of this screen"), "screen copy");
    if (status.ok()) {
        select(copies, SelectMode::Replace);
        report_missing_references(copies, status);
    }
    return status;
}

Status EditorController::add_stock_button(std::span<const persist::StockKiosk> templates, const Trs& at) {
    Status skipped;
    Result<persist::StockButtonPick> pick = survey_stock_buttons(session_.corpus(), templates, skipped);
    if (!pick.has_value()) return failed(pick);
    Status added = add_stock_button(pick.value(), at);
    for (const Diagnostic& d : skipped.diagnostics()) added.add(d);
    return added;
}

namespace {

constexpr std::string_view kTemplateLighting = "template:";

struct SoundPose {
    FieldId x, y, z, w, scale, transform;
};

std::optional<SoundPose> sound_pose_fields(CsNameHash sound) {
    const auto id = [&](std::string_view name) { return codecs::record_field_id(sound, name); };
    const std::optional<FieldId> x = id("orientation.x"), y = id("orientation.y"), z = id("orientation.z"),
                                 w = id("orientation.w"), scale = id("scale"), transform = id("transform");
    if (!x || !y || !z || !w || !scale || !transform) return std::nullopt;
    return SoundPose{*x, *y, *z, *w, *scale, *transform};
}

const model::FieldValue* field_of(const model::ComponentInstance& c, FieldId id) {
    for (const auto& [field, value] : c.fields) {
        if (field == id) return &value;
    }
    return nullptr;
}

f32 f32_of(const model::ComponentInstance& c, FieldId id) {
    const model::FieldValue* v = field_of(c, id);
    const f32* f = v == nullptr ? nullptr : std::get_if<f32>(&v->v);
    return f == nullptr ? 0.f : *f;
}

// A zero quaternion or scale puts the emitter nowhere: its lines post and are never heard.
bool collapsed(const model::ComponentInstance& c, const SoundPose& p) {
    const f32 x = f32_of(c, p.x), y = f32_of(c, p.y), z = f32_of(c, p.z), w = f32_of(c, p.w);
    return x * x + y * y + z * z + w * w < 0.5f || f32_of(c, p.scale) <= 0.f;
}

// Read once per file version: preflight asks on every refresh.
std::optional<MapTemplate> project_template(const EditorSession& session) {
    const std::string& lighting = session.lighting_source();
    if (!lighting.starts_with(kTemplateLighting)) return std::nullopt;
    std::filesystem::path dir = available_templates_dir();
    if (dir.empty()) dir = executable_dir() / "templates";
    const std::string name = lighting.substr(kTemplateLighting.size()) + ".tsv";
    std::filesystem::path file = dir / name;
    std::error_code ec;
    std::filesystem::file_time_type stamp = std::filesystem::last_write_time(file, ec);
    if (ec) {
        file = dir / kStartersFolder / name;
        stamp = std::filesystem::last_write_time(file, ec);
    }
    if (ec) return std::nullopt;
    static std::mutex mutex;
    static std::unordered_map<std::string, std::pair<std::filesystem::file_time_type, std::optional<MapTemplate>>> cache;
    std::lock_guard lock(mutex);
    auto& [read_at, held] = cache[echo::path_utf8(file)];
    if (read_at != stamp || !held) {
        Result<MapTemplate> t = read_template(file);
        read_at = stamp;
        held = t.has_value() ? std::optional<MapTemplate>(std::move(t.value())) : std::nullopt;
    }
    return held;
}

Result<kits::Kit> restore_kit(const MapTemplate& t, const std::unordered_map<u64, const model::Actor*>& in_source,
                              std::span<const u64> missing) {
    kits::Kit kit;
    kit.key = "restore_" + t.key;
    kit.title = "Missing pieces of " + t.title;
    kit.description = "The stock objects the " + t.title + " template keeps that this map lacked, put back by Restore.";
    kit.source = t.source;
    const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    const std::optional<FieldId> asset_field = codecs::record_field_id(script, "scriptasset");
    for (const u64 nodeid : missing) {
        const auto found = in_source.find(nodeid);
        if (found == in_source.end()) {
            const std::string kept_object = shown_symbol(nodeid);
            const Status stale = refused("TEMPLATE.STALE", "The template '" + t.title + "' keeps object " + kept_object + ", which " + t.source
                                                               + " in this game data does not have. " + std::string(echo::kits::stale_template_advice()));
            return std::vector<Diagnostic>(stale.diagnostics().begin(), stale.diagnostics().end());
        }
        kits::Why why{kits::WhyKind::Ref};
        why.from = nodeid;
        why.field = "keep";
        // Fixed: each enters at its stock transform; author_relative_moves then follows the goals.
        kit.members.push_back({nodeid, kits::Naming::Keep, kits::Pose::Fixed, why, std::nullopt});
        for (const model::ComponentInstance& c : found->second->components) {
            if (c.system != script || !asset_field) continue;
            const model::FieldValue* asset = field_of(c, *asset_field);
            const Symbol64* named = asset == nullptr ? nullptr : std::get_if<Symbol64>(&asset->v);
            if (named != nullptr) kit.scripts.push_back({static_cast<u64>(*named), nodeid, false});
        }
    }
    return kit;
}

bool same_value(const model::FieldValue& a, const model::FieldValue& b) {
    const f32 *fa = std::get_if<f32>(&a.v), *fb = std::get_if<f32>(&b.v);
    if (fa != nullptr && fb != nullptr) return *fa == *fb;
    const Symbol64 *sa = std::get_if<Symbol64>(&a.v), *sb = std::get_if<Symbol64>(&b.v);
    return sa != nullptr && sb != nullptr && *sa == *sb;
}

bool same_pose(const Trs& a, const Trs& b) {
    return a.pos.x == b.pos.x && a.pos.y == b.pos.y && a.pos.z == b.pos.z && a.rot.x == b.rot.x && a.rot.y == b.rot.y
           && a.rot.z == b.rot.z && a.rot.w == b.rot.w && a.scale.x == b.scale.x && a.scale.y == b.scale.y && a.scale.z == b.scale.z;
}

f32 distance2(const Vec3& a, const Vec3& b) {
    const f32 x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}

// Each restored top-level object keeps its stock offset from the nearest gameplay piece both levels hold by
// identity (a team's goal, the disc), followed to where that piece now stands: moved, turned and resized.
Status author_relative_moves(const model::Document& placed, const model::Document& source,
                             const std::unordered_map<u64, const model::Actor*>& in_source, std::span<const u64> restored,
                             std::vector<persist::AuthoredCommand>& parts) {
    std::unordered_map<std::string, const model::Actor*> now;   // nullptr: the identity is held twice
    for (const model::Actor& a : placed.actors) {
        if (std::optional<std::string> identity = model::gameplay_identity(a)) {
            const auto [it, fresh] = now.emplace(std::move(*identity), &a);
            if (!fresh) it->second = nullptr;
        }
    }
    std::vector<std::pair<const model::Actor*, const model::Actor*>> anchors;   // (stock, as it now stands)
    for (const model::Actor& a : source.actors) {
        const std::optional<std::string> identity = model::gameplay_identity(a);
        const auto it = identity ? now.find(*identity) : now.end();
        if (it != now.end() && it->second != nullptr && !it->second->parent) anchors.emplace_back(&a, it->second);
    }
    if (anchors.empty()) return {};
    for (const u64 nodeid : restored) {
        const model::Actor& stock = *in_source.at(nodeid);
        const model::Actor* moved = model::find_actor_by_nodeid(placed, static_cast<ActorNameHash>(nodeid));
        if (stock.parent || moved == nullptr || moved->parent) continue;   // a child rides on its parent
        const auto nearest = std::ranges::min_element(anchors, {}, [&](const auto& anchor) {
            return distance2(anchor.first->transform.pos, stock.transform.pos);
        });
        const Trs& from = nearest->first->transform;
        const Trs& to = nearest->second->transform;
        if (same_pose(from, to)) continue;
        const f32 from_size = from.scale.x + from.scale.y + from.scale.z;
        const f32 grow = from_size > 0.f ? (to.scale.x + to.scale.y + to.scale.z) / from_size : 1.f;
        const Vec3 offset{from.pos.x + (stock.transform.pos.x - from.pos.x) * grow, from.pos.y + (stock.transform.pos.y - from.pos.y) * grow,
                          from.pos.z + (stock.transform.pos.z - from.pos.z) * grow};
        const kits::KitPlacement rigid = kits::kit_placement(from, to);
        Trs next = stock.transform;
        next.pos = kits::place_point(rigid, offset);
        next.rot = kits::place_rotation(rigid, stock.transform.rot);
        next.scale = {stock.transform.scale.x * grow, stock.transform.scale.y * grow, stock.transform.scale.z * grow};
        Result<persist::AuthoredCommand> move = persist::author_set_transform(moved->id, moved->nodeid, next, moved->transform);
        if (!move.has_value()) return failed(move);
        parts.push_back(std::move(move.value()));
        const inspect::ActorMove follow{moved->id, moved->transform, next};
        inspect::add_transform_dependents(placed, std::span<const inspect::ActorMove>(&follow, 1), parts);
    }
    return {};
}

Status author_sound_poses(const model::Document& doc, const std::unordered_map<u64, const model::Actor*>& in_source,
                          std::span<const ActorId> silent, std::vector<persist::AuthoredCommand>& parts) {
    using VK = registry::ValueKind;
    const CsNameHash sound = codecs::system_of_type("CSoundCRWin10");
    const std::optional<SoundPose> pose = sound_pose_fields(sound);
    if (!pose) return {};
    for (const ActorId id : silent) {
        const model::Actor* a = model::find_actor(doc, id);
        if (a == nullptr) continue;
        const auto stock_actor = in_source.find(static_cast<u64>(a->nodeid));
        for (const model::ComponentInstance& c : a->components) {
            if (c.system != sound || !collapsed(c, *pose)) continue;
            const model::ComponentInstance* stock = nullptr;
            if (stock_actor != in_source.end()) {
                for (const model::ComponentInstance& s : stock_actor->second->components) {
                    if (s.system == sound && s.instance_name == c.instance_name && !collapsed(s, *pose)) stock = &s;
                }
            }
            const auto unit = [&](FieldId field) {
                if (field == pose->transform) return model::FieldValue{VK::Sym, static_cast<Symbol64>(~u64{0})};
                return model::FieldValue{VK::F32, f32{field == pose->w || field == pose->scale ? 1.f : 0.f}};
            };
            for (const FieldId field : {pose->x, pose->y, pose->z, pose->w, pose->scale, pose->transform}) {
                const model::FieldValue* stock_value = stock == nullptr ? nullptr : field_of(*stock, field);
                const model::FieldValue next = stock_value != nullptr ? *stock_value : unit(field);
                const model::FieldValue* held = field_of(c, field);
                const model::FieldValue previous =
                    held != nullptr ? *held
                                    : (field == pose->transform ? model::FieldValue{VK::Sym, Symbol64{}} : model::FieldValue{VK::F32, f32{0.f}});
                if (same_value(previous, next)) continue;
                Result<persist::AuthoredCommand> set =
                    persist::author_set_field(a->id, a->nodeid, sound, c.instance_name, field, next, previous, "Sound at its stock position");
                if (!set.has_value()) return failed(set);
                parts.push_back(std::move(set.value()));
            }
        }
    }
    return {};
}

}  // namespace

namespace {
bool g_keep_silent_sounds = false;
}  // namespace

namespace detail {

void plant_keep_silent_sounds_for_test(bool on) { g_keep_silent_sounds = on; }

}  // namespace detail

bool template_unread(const EditorSession& session) {
    return session.is_open() && session.lighting_source().starts_with(kTemplateLighting) && !project_template(session);
}

const model::Document* stock_to_compare(const model::Document& doc, const std::filesystem::path& corpus, const std::string& level,
                                        const EditorController::TemplateGap& gap, bool unread) {
    Status status;
    if (!gap.source.empty()) return gap.missing.empty() ? nullptr : kit_source(corpus, gap.source, status);
    if (unread) return nullptr;
    const auto poses = codecs::import_pose_map(doc);
    if (!poses) return nullptr;
    std::unordered_set<u64> held;
    for (const model::Actor& actor : doc.actors) held.insert(static_cast<u64>(actor.nodeid));
    // Reading the game's level takes seconds the first time: only once something of it is gone.
    if (std::ranges::all_of(*poses, [&](const auto& pose) { return held.contains(pose.first); })) return nullptr;
    return kit_source(corpus, persist::source_level(doc, level).level, status);
}

EditorController::TemplateGap EditorController::template_gap() const {
    TemplateGap gap;
    if (!session_.is_open()) return gap;
    const std::optional<MapTemplate> t = project_template(session_);
    if (!t) return gap;
    gap.template_title = t->title;
    gap.source         = t->source;
    const model::Document& doc = document();
    std::unordered_set<u64> held;
    held.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) held.insert(static_cast<u64>(a.nodeid));
    for (const u64 nodeid : t->keep) {
        if (!held.contains(nodeid)) gap.missing.push_back(nodeid);
    }
    const CsNameHash sound = codecs::system_of_type("CSoundCRWin10");
    if (const std::optional<SoundPose> pose = sound_pose_fields(sound)) {
        for (const model::Actor& a : doc.actors) {
            if (std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) { return c.system == sound && collapsed(c, *pose); })) {
                gap.silent_sounds.push_back(a.id);
            }
        }
    }
    return gap;
}

Status EditorController::silence_first_sound_for_test() {
    const CsNameHash sound = codecs::system_of_type("CSoundCRWin10");
    const std::optional<SoundPose> pose = sound_pose_fields(sound);
    if (!pose) return Status(std::vector<Diagnostic>{{Severity::Blocking, "TEST.SOUND", "CSoundCR has no pose fields in this build.", {}, {}}});
    for (const model::Actor& a : document().actors) {
        for (const model::ComponentInstance& comp : a.components) {
            if (comp.system != sound || collapsed(comp, *pose)) continue;
            const model::FieldValue* held = field_of(comp, pose->scale);
            const model::FieldValue previous = held != nullptr ? *held : model::FieldValue{registry::ValueKind::F32, f32{1.f}};
            return apply_authored(persist::author_set_field(a.id, a.nodeid, sound, comp.instance_name, pose->scale,
                                                              model::FieldValue{registry::ValueKind::F32, f32{0.f}}, previous,
                                                              "Silence a Sound"),
                                    "test");
        }
    }
    return Status(std::vector<Diagnostic>{{Severity::Blocking, "TEST.SOUND", "The map has no Sound with a position.", {}, {}}});
}

Status EditorController::heal_silent_sounds() {
    if (g_keep_silent_sounds) return {};
    const TemplateGap gap = template_gap();
    if (gap.silent_sounds.empty()) return {};
    std::unordered_map<u64, const model::Actor*> in_source;
    Status unread;
    if (const model::Document* source = kit_source(session_.corpus(), gap.source, unread)) {
        in_source.reserve(source->actors.size());
        for (const model::Actor& a : source->actors) in_source.emplace(static_cast<u64>(a.nodeid), &a);
    }
    std::vector<persist::AuthoredCommand> parts;
    if (Status posed = author_sound_poses(document(), in_source, gap.silent_sounds, parts); !posed.ok()) return posed;
    if (parts.empty()) return {};
    Result<persist::AuthoredCommand> authored = parts.size() == 1
        ? Result<persist::AuthoredCommand>(std::move(parts.front()))
        : persist::author_compound(std::move(parts), "Give Sounds their stock position");
    Status applied = apply_authored(std::move(authored), "sound heal");
    if (!applied.ok()) return applied;
    applied.add({Severity::Info, "TEMPLATE.SOUND_HEALED",
                 std::to_string(gap.silent_sounds.size()) + " object(s) had a Sound with an empty position, so what it plays "
                     "(such as the countdown voice) would not be heard. Each was given its stock position; Undo puts the old "
                     "values back.",
                 {}, {}});
    return applied;
}

Status EditorController::restore_template_pieces() {
    if (!session_.is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::optional<MapTemplate> t = project_template(session_);
    if (!t) return refused("TEMPLATE.NOT_FROM_TEMPLATE", "This map was not made from a template, so no template piece is missing.");
    const TemplateGap gap = template_gap();
    if (gap.missing.empty() && gap.silent_sounds.empty()) {
        return refused("TEMPLATE.NOTHING_MISSING", "This map holds every piece its template keeps, and every Sound has a position.");
    }
    Status status;
    const model::Document* source = kit_source(session_.corpus(), t->source, status);
    if (source == nullptr) return status;
    std::unordered_map<u64, const model::Actor*> in_source;
    in_source.reserve(source->actors.size());
    for (const model::Actor& a : source->actors) in_source.emplace(static_cast<u64>(a.nodeid), &a);

    std::vector<persist::AuthoredCommand> parts;
    if (!gap.missing.empty()) {
        Result<kits::Kit> kit = restore_kit(*t, in_source, gap.missing);
        if (!kit.has_value()) return failed(kit);
        Result<persist::KitData> data = persist::read_kit_data(kits_dir());
        if (!data.has_value()) return failed(data);
        const std::optional<std::string>& parent_level = session_.settings().parent_level_name;
        Result<persist::KitPlan> plan =
            plan_kit(session_, document(), parent_level, kit.value(), data.value(), Trs{}, persist::KitFill::All, carried_rows_);
        if (!plan.has_value()) return failed(plan);
        for (const Diagnostic& d : plan.value().notes) status.add(d);
        // The same insertion staged on a copy whose stack issues the live stack's next ids names the objects the
        // moves below go to, so the moves join the insertion's undo step.
        model::Document scratch = document();
        model::CommandStack scratch_stack(scratch);
        scratch_stack.continue_ids_from(session_.commands());
        Result<persist::KitPlan> staging =
            plan_kit(session_, scratch, parent_level, kit.value(), data.value(), Trs{}, persist::KitFill::All, carried_rows_);
        if (!staging.has_value()) return failed(staging);
        scratch_stack.apply(std::move(staging.value().cmd.command));
        parts.push_back(std::move(plan.value().cmd));
        if (Status moved = author_relative_moves(scratch, *source, in_source, gap.missing, parts); !moved.ok()) return moved;
    }
    if (Status posed = author_sound_poses(document(), in_source, gap.silent_sounds, parts); !posed.ok()) return posed;
    if (parts.empty()) return refused("TEMPLATE.NOTHING_MISSING", "Nothing needed restoring.");
    Result<persist::AuthoredCommand> authored = parts.size() == 1
        ? Result<persist::AuthoredCommand>(std::move(parts.front()))
        : persist::author_compound(std::move(parts), "Restore " + t->title + " pieces");
    const Status applied = apply_authored(std::move(authored), "template restore");
    for (const Diagnostic& d : applied.diagnostics()) status.add(d);
    return status;
}

namespace {

Diagnostic kit_note(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Info, std::move(code), std::move(message), std::move(subject), {}};
}

std::string kit_key_from(std::string_view title) {
    std::string key = "my_";
    for (const char ch : title) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (std::isalnum(u)) key += static_cast<char>(std::tolower(u));
        else if (key.back() != '_') key += '_';
    }
    while (key.size() > 3 && key.back() == '_') key.pop_back();
    return key.size() > 3 ? key : std::string("my_kit");
}

std::vector<Diagnostic> kit_refusal(std::string code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}

// `objects`, all from the game level `source`, as the game ships them and with what they need.
Result<kits::Kit> kit_of_game_objects(const model::Document& source, const std::string& level, std::span<const model::Actor* const> objects,
                                      std::string_view title) {
    std::vector<kits::ClosureRoot> roots;
    Vec3 sum{};
    f32  floor = 0;
    for (const model::Actor* object : objects) {
        const Vec3 at = object->transform.pos;
        floor = roots.empty() ? at.y : std::min(floor, at.y);
        sum = {sum.x + at.x, sum.y + at.y, sum.z + at.z};
        roots.push_back({static_cast<u64>(object->nodeid), kits::Role::Spawn, true, true});
    }
    Result<kits::Closure> closure = persist::kit_closure(source, roots, kits::ClosureOptions{});
    if (!closure.has_value()) return std::vector<Diagnostic>(closure.diagnostics().begin(), closure.diagnostics().end());
    const kits::Closure& cl = closure.value();
    if (!cl.unclassified.empty()) {
        const std::string outside = shown_symbol(cl.unclassified.front().target);
        return kit_refusal("KIT.SELECTION.OUTSIDE_REF", "A selected object's " + cl.unclassified.front().field + " names object " + outside +
                                                            ", which the piece can't take along. Add that object to the selection.");
    }
    kits::Kit kit;
    kit.key = kit_key_from(title);
    kit.title = title.empty() ? kit.key : std::string(title);
    kit.description = "Saved from " + level + " with Save as my own piece.";
    kit.source = level;
    for (const kits::ClosureMember& m : cl.members) kit.members.push_back({m.nodeid, m.naming, m.pose, m.why, m.identity});
    kit.aliases = cl.aliases;
    kit.drops = cl.drops;
    kit.scene_rows = cl.scene_rows;
    kit.root_shapes = cl.root_shapes;
    kit.balance_owners = cl.balance_owners;
    kit.scripts = cl.scripts;
    const f32 n = static_cast<f32>(roots.size());
    kit.anchor.pos = {sum.x / n, floor, sum.z / n};
    return kit;
}

}  // namespace

Result<PieceKit> piece_as_kit(const std::filesystem::path& corpus, const OwnPiece& piece) {
    const std::string&     level = piece.settings.level_name;
    Status                 status;
    const model::Document* source = corpus.empty() ? nullptr : kit_source(corpus, level, status);
    if (source == nullptr) return kit_refusal("SHARE.PIECE_SOURCE", piece.title + " can't be sent as a file: the game's level it came from can't be read here.");

    std::unordered_map<u64, const model::Actor*> in_source;
    in_source.reserve(source->actors.size());
    for (const model::Actor& a : source->actors) in_source.emplace(static_cast<u64>(a.nodeid), &a);
    std::vector<const model::Actor*> objects;
    for (const u64 nodeid : piece.objects) {
        if (const auto stock = in_source.find(nodeid); stock != in_source.end()) objects.push_back(stock->second);
    }
    if (objects.empty()) {
        return kit_refusal("SHARE.PIECE_NO_STOCK", piece.title + " can't be sent as a file: a file holds only objects that came with the game's level, and this piece "
                                                   "has none. Send your model and picture files instead; your friend adds them with Import in the Library.");
    }
    Result<kits::Kit> kit = kit_of_game_objects(*source, level, objects, piece.title);
    if (!kit.has_value()) return std::vector<Diagnostic>(kit.diagnostics().begin(), kit.diagnostics().end());

    PieceKit out{std::move(kit.value()), objects.size(), {}};
    const auto stays = [&](std::size_t count, const char* one, const char* many) {
        if (count != 0) out.without.push_back(std::to_string(count) + " " + (count == 1 ? one : many));
    };
    stays(piece.objects.size() - objects.size(), "object you placed yourself", "objects you placed yourself");
    stays(piece.doc.lights.size(), "light", "lights");
    stays(piece.graphs.size(), "script", "scripts");
    stays(piece.sounds.sounds.size(), "sound of your own", "sounds of your own");
    stays(static_cast<std::size_t>(std::ranges::count_if(piece.doc.resources, [](const model::Resource& r) { return persist::is_own_resource(r.kind); })),
          "model, picture or material of your own", "models, pictures and materials of your own");
    return out;
}

Result<SavedKit> save_selection_as_kit(EditorController& c, std::string_view title) {
    const auto refuse = [](std::string code, std::string message) { return Result<SavedKit>(kit_refusal(std::move(code), std::move(message))); };
    const EditorSession& session = c.session();
    if (!session.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const std::span<const ActorId> picked = c.selection().actors();
    if (picked.empty()) return refuse("KIT.SELECTION.EMPTY", "Select the objects for your own piece first.");
    const std::string& level = session.settings().level_name;
    if (level.empty() || session.corpus().empty())
        return refuse("KIT.SELECTION.NO_SOURCE", "A piece names the game's objects in this map's stock level, and this map has no stock level to name.");
    Status status;
    const model::Document* source = kit_source(session.corpus(), level, status);
    if (source == nullptr) return std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end());

    std::unordered_map<u64, const model::Actor*> in_source;
    in_source.reserve(source->actors.size());
    for (const model::Actor& a : source->actors) in_source.emplace(static_cast<u64>(a.nodeid), &a);
    const std::unordered_set<ActorId> wanted(picked.begin(), picked.end());

    SavedKit saved;
    std::vector<const model::Actor*> objects;
    for (const model::Actor& a : c.document().actors) {
        if (!wanted.contains(a.id)) continue;
        const auto stock = in_source.find(static_cast<u64>(a.nodeid));
        if (stock == in_source.end()) {
            // Hard rule: a kit names the game's objects by reference; an object of the user's own has no reference.
            saved.notes.push_back(kit_note("KIT.SELECTION.OWN_OBJECT", "'" + shown_object_name(a) + "' is your own object, not one of " + level +
                                                                           "'s; a piece names the game's objects only, so it is left out.", a.name));
            continue;
        }
        objects.push_back(stock->second);
    }
    if (objects.empty()) return refuse("KIT.SELECTION.NO_STOCK", "None of the selected objects is one of " + level + "'s own objects, so there is nothing a piece can hold.");

    Result<kits::Kit> made = kit_of_game_objects(*source, level, objects, title);
    if (!made.has_value()) return std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end());
    kits::Kit& kit = made.value();

    std::unordered_set<std::string> keys;
    for (const Result<kits::Kit>& k : kits::read_kits(kits_dir())) {
        if (k.has_value()) keys.insert(k.value().key);
    }
    const std::string base = kit.key;
    for (int n = 2; keys.contains(kit.key); ++n) kit.key = base + "_" + std::to_string(n);
    if (title.empty()) kit.title = kit.key;

    const std::filesystem::path file = kits_save_dir() / (echo::path_from_utf8(kit.key) += ".tsv");
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        kits::write_kit(out, kit);
        out.flush();
        if (!out) return refuse("KIT.SELECTION.WRITE", "Could not write " + echo::path_utf8(file) + "; check that the folder is writable and the disk has room.");
    }
    saved.key = kit.key;
    saved.notes.push_back(kit_note("KIT.SELECTION.AS_SHIPPED", "The piece '" + kit.title + "' keeps " + std::to_string(objects.size()) +
                                                                   " object(s) as " + level + " ships them; changes made to them in this map are not part of it.", kit.key));
    return saved;
}

}  // namespace echo::ui
