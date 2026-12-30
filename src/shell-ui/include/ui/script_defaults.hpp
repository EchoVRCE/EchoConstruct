#pragma once
// What a script value is when the user hasn't changed it: the script's own start value, and what the game's levels
// store on their objects. Both are read from the installed game on one worker thread; none of it ships.
#include <ui/script_instances.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace echo::ui {

// Has the script's schema (script::schema_for) read, unless it was asked for before. UI thread, never waits.
void request_script_schema(const std::filesystem::path& corpus, u64 asset);
// Moves whenever a schema or the game's stored values arrive.
u64 script_defaults_generation();

// The values the game's levels store on the objects that run scripts.
class StockScriptValues {
public:
    static StockScriptValues load(const std::filesystem::path& corpus);

    struct Object {
        std::vector<script::StoredValue> values;
        // The game leaves a value it doesn't store to the script.
        const script::ScriptParamValue* find(const script::ParamKey&) const;
        bool twice(const script::ParamKey&) const;   // two rows under one key: which of them a value is can't be told
    };
    // The object as `level` has it. In a map with another name: as the game's levels have it, when they agree.
    const Object* find(std::string_view level, u64 nodeid, Symbol64 instance, u64 asset) const;
    // The game has the object, but its levels give it different values, so find() can't say which are this map's.
    bool levels_disagree(std::string_view level, u64 nodeid, Symbol64 instance, u64 asset) const;

private:
    struct Placed {
        u64      level{}, nodeid{}, instance{}, asset{};
        Object   object;
    };
    std::unordered_multimap<u64, Placed> by_object_;   // by nodeid
};
// Null until they are read; the first call starts that.
std::shared_ptr<const StockScriptValues> stock_script_values(const std::filesystem::path& corpus);

}  // namespace echo::ui
