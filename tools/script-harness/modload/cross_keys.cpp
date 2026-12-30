// mod_load --cross-keys <corpus>
//
// Every stock level's CScriptCR override rows, checked for a row whose name is one variable of its
// script and whose id is another variable's id key. script_set_variable answers such a row by the
// order of its compare chain, which the graph does not carry; the editor refuses to export one
// (SCR.CODEGEN.VAR_ID_CROSSED), so stock must hold none.
//
// The check ignores the row table's type: a variable of another type cannot meet the row in the chain,
// so counting it only widens the net. A script whose chain cannot be read (the lift refuses it, so the
// editor never rebuilds it) is counted apart, with its rows whose id is neither 0 nor their own name.
// Prints CROSS-KEYS PASS when no row of a readable script is crossed.

#include "harness.hpp"

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;

namespace {

// Every per-actor override table the CScriptCR record nests; one this build's schema lacks is skipped.
constexpr const char* kOverrideTables[] = {"actordata", "intdata",    "uintdata",   "floatdata",       "realdata",
                                           "real2data", "real3data",  "real4data",  "booldata",        "flagdata",
                                           "symboldata", "stringdata", "quatdata",  "rotationdata",    "soundsymboldata"};

struct ScriptKeys {
    bool                ok = false;
    std::string         why;
    std::set<u64>       names;     // every variable's name hash
    std::map<u64, u64>  owner_of;  // id key -> the variable it belongs to
};

std::optional<u64> as_u64(const echo::model::FieldValue* v) {
    if (v == nullptr) return std::nullopt;
    if (const auto* s = std::get_if<echo::Symbol64>(&v->v)) return static_cast<u64>(*s);
    if (const auto* r = std::get_if<u64>(&v->v)) return *r;
    return std::nullopt;
}

std::string hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(v));
    return b;
}

ScriptKeys keys_of(const fs::path& container, u64 asset) {
    ScriptKeys out;
    auto module = es::ScriptModule::open(read_bytes(container), hex(asset));
    if (!module.has_value()) {
        out.why = "module does not open";
        return out;
    }
    const es::FlowFacts facts = es::lift_flow_facts(module.value());
    if (!facts.id_keys_residue.empty()) {
        out.why = facts.id_keys_residue.front();
        return out;
    }
    for (const std::string& v : facts.data_variables) out.names.insert(std::stoull(v.substr(v.rfind('_') + 1), nullptr, 16));
    for (const auto& [name, key] : facts.variable_id_keys) out.owner_of.emplace(key, name);
    out.ok = true;
    return out;
}

}  // namespace

int run_cross_keys(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: mod_load --cross-keys <corpus>\n");
        return 2;
    }
    const fs::path corpus = argv[2];
    const echo::codecs::CrEmitter* script_cr = nullptr;
    for (const auto& e : echo::codecs::cr_emitters()) {
        if (e.type_name == "CScriptCRWin10") script_cr = &e;
    }
    if (script_cr == nullptr) {
        std::printf("CROSS-KEYS FAIL no CScriptCRWin10 emitter\n");
        return 1;
    }
    const auto asset_field = echo::codecs::record_field_id(script_cr->system, "scriptasset");
    struct Table {
        std::string                 name;
        echo::model::NestedFieldRef id, row_name;
    };
    std::vector<Table> tables;
    for (const char* t : kOverrideTables) {
        auto id = echo::model::NestedAccess::resolve(script_cr->system, t, "id");
        auto name = echo::model::NestedAccess::resolve(script_cr->system, t, "name");
        if (id.ok() && name.ok()) tables.push_back({t, id.value(), name.value()});
    }
    if (!asset_field || tables.empty()) {
        std::printf("CROSS-KEYS FAIL CScriptCRWin10 has no scriptasset or no override table\n");
        return 1;
    }
    std::string table_list;
    for (const Table& t : tables) table_list += (table_list.empty() ? "" : ",") + t.name;
    std::printf("CROSS-KEYS tables: %s\n", table_list.c_str());

    const auto containers = index_containers(corpus / "StreamingScriptWin10");
    std::map<u64, ScriptKeys> scripts;
    int levels = 0, unread_levels = 0, script_rows = 0, unread_scripts = 0, crossed = 0;
    long rows = 0, by_id = 0, unread_rows = 0, unread_keyed_rows = 0;
    for (const auto& entry : fs::directory_iterator(corpus / "CScriptCRWin10")) {
        const std::string level = entry.path().stem().string();
        auto loaded = echo::importers::import_level_document(corpus, level, false);
        if (!loaded.has_value()) {
            std::printf("CROSS-KEYS level %s not imported: %s\n", level.c_str(), loaded.diagnostics().front().message.c_str());
            ++unread_levels;
            continue;
        }
        ++levels;
        for (const auto& actor : loaded.value()->doc.actors) {
            for (const auto& c : actor.components) {
                if (echo::codecs::cr_emitter_for_system(c.system) != script_cr) continue;
                const echo::model::FieldValue* held = nullptr;
                for (const auto& [field, value] : c.fields) {
                    if (field == *asset_field) held = &value;
                }
                const std::optional<u64> asset = as_u64(held);
                if (!asset) continue;
                ++script_rows;
                auto [it, fresh] = scripts.try_emplace(*asset);
                if (fresh) {
                    const auto container = containers.find(*asset);
                    if (container == containers.end()) it->second.why = "no container";
                    else it->second = keys_of(container->second, *asset);
                    if (!it->second.ok) {
                        std::printf("CROSS-KEYS script %s unread: %s\n", hex(*asset).c_str(), it->second.why.c_str());
                        ++unread_scripts;
                    }
                }
                const ScriptKeys& keys = it->second;
                for (const Table& t : tables) {
                    const auto ids = echo::model::NestedAccess::read(c, t.id);
                    const auto names = echo::model::NestedAccess::read(c, t.row_name);
                    for (std::size_t r = 0; r < ids.size() && r < names.size(); ++r) {
                        ++rows;
                        const std::optional<u64> id = as_u64(ids[r]), name = as_u64(names[r]);
                        if (!keys.ok) {
                            ++unread_rows;
                            unread_keyed_rows += id && *id != 0 && *id != name.value_or(0);
                            continue;
                        }
                        if (!id || !name || *id == 0) continue;
                        const auto owner = keys.owner_of.find(*id);
                        if (owner == keys.owner_of.end()) continue;
                        ++by_id;
                        if (owner->second == *name || !keys.names.count(*name)) continue;
                        ++crossed;
                        std::printf("CROSS-KEYS crossed: level %s actor %s script %s %s row %zu: name %s is a variable, id %s is %s's key\n",
                                    level.c_str(), actor.name.c_str(), hex(*asset).c_str(), t.name.c_str(), r, hex(*name).c_str(),
                                    hex(*id).c_str(), hex(owner->second).c_str());
                    }
                }
            }
        }
    }
    const bool pass = crossed == 0 && unread_levels == 0;
    std::printf("CROSS-KEYS %s: %d levels read (%d not), %d script rows, %zu scripts (%d unread), %ld override rows, "
                "%ld with an id some variable is keyed by, %d crossed; unread scripts' rows %ld, %ld of them keyed apart from their name\n",
                pass ? "PASS" : "FAIL", levels, unread_levels, script_rows, scripts.size(), unread_scripts, rows, by_id, crossed,
                unread_rows, unread_keyed_rows);
    return pass ? 0 : 1;
}
