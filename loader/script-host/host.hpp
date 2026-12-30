// The one script module the game loads for every script of a map that comes as a program.
#pragma once

#include "../script-check/client_script.h"
#include "program.hpp"

#include <memory>
#include <string>


namespace script_host {

inline constexpr int kSets = 1024;   // the last one serves scripts the host doesn't know: they do nothing

// Works a checked program out for this host; the checked one can be closed afterwards. Null: refused, and why.
std::unique_ptr<Program> build_program(const client_script_program& in, std::string& why);

// The programs of the map that loads next, by the hash the game's record of a script carries. False: no set is left.
bool offer(u64 script, std::unique_ptr<Program> program);

// Takes one program back, for another map's of the same script. Null: there is none.
std::unique_ptr<Program> take_back(u64 script);

// Whether a record of the game still holds this script.
bool in_use(u64 script);

// Takes every program back. Only when the game has no script of the map any more.
void clear();

// The game's call for each of its script records.
void setup(Bindings* table);

}  // namespace script_host
