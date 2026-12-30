#pragma once
// The Quest port witness (QUEST_EXPORT_DESIGN C4, FA-Q-05), private to the quest library and its tests: which wire
// port names each node class's static `Bind` hands the engine's resolver in the Quest stock script modules.
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::quest::detail {

using PortWitness = std::unordered_map<u64, std::vector<std::string>>;   // QuestExportContext::quest_ports

// Adds each `<CLASS>::Bind` of one StreamingScriptAndroid resource (16-byte id, u32 size, AArch64 ELF, u32 0): the
// typehash it passes the resolver, and every port name string passed alongside it. A Bind whose resolver calls do not
// carry exactly one typehash adds nothing (CUENODE and EXTERNALFUNCTIONNODE take other signatures); neither do
// damaged bytes. Straight-line decode: Bind bodies have no branches, and the one-typehash check guards the rest.
void witness_bind_ports(std::span<const u8> module_resource, PortWitness& out);

// Sorts and dedupes every class's ports, so a census is the same whatever order its modules were read in.
void finish_witness(PortWitness& witness);

}  // namespace echo::quest::detail
