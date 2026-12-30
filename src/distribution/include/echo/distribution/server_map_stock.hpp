#pragma once
// What the game's own maps start with on a server: network ids, shared variables and the events that set them.
// None of it is in the level files. A map made from a stock level begins with these rows.
#include <span>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::dist::server_map::stock {

// Rows of one map stand together, in the recorded order. `map` is the level a session asks for.
struct IdRow {
    std::string_view map, id, level;   // "mpl_combat_fission", "climax", "mpl_combat_fission_climax"
    u64              name{};
    u16              handle{};
};
struct VarRow {
    std::string_view map;
    u32              stream{};
    u64              name{};     // of the variable
    u16              handle{};   // whose; 0: nobody's, `name` is the key
    bool             core{};     // the server's own rules write it
    u64              raw{};
    std::string_view label;
};
struct StartRow { u64 key{}, raw{}; };
struct ReflexRow {
    std::string_view map;
    u64              symbol{}, module{};   // both 0: the payload reaching track point `at`
    u16              at{};                 // else the handle of the event's target
    u64              name{};
    u16              handle{};             // as in VarRow
    u64              raw{};
};

// A loose object that belongs to the server again so long after its player let go of it.
struct ReturnRow {
    std::string_view map, id;
    u16              handle{};
    u32              after_ms{};
};

std::span<const IdRow>     ids();
std::span<const VarRow>    vars();
std::span<const StartRow>  private_arena();
std::span<const ReflexRow> reflexes();
std::span<const ReturnRow> returns();

}  // namespace echo::dist::server_map::stock
