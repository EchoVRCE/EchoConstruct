#pragma once
// The assistant's copies of objects, all made by EditorController::copy_objects (ops_objects.cpp).
#include <span>
#include <string>
#include <vector>

#include "op_registry.hpp"

namespace echo::agent {

struct CopiesMade {
    std::vector<std::vector<std::string>> roots;    // per round, the copy of each object, in the objects' order
    OpResult                              result;   // `added`: per round the roots, then their parts
};
// One copy of the whole set per round, each object at its place in that round. Links inside the set follow the copies.
Result<CopiesMade> make_copies(OpContext&, std::span<const ActorId> objects, const std::vector<std::vector<Trs>>& rounds);

}  // namespace echo::agent
