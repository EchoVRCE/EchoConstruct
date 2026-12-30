#pragma once

// A test launch's offline start (LoaderHost::offline_launch): the game goes straight into the -level map and hosts it
// itself, with no servers. Two CR15Game vtable slots, both pointer stores in .rdata:
//   slot 2, the command-line syntax builder: after it runs, register -offline and -windowed. The engine discards the
//     whole line at the first switch nothing registered.
//   slot 0, CLI.APPLY: before it, the "not in VR" bit for -windowed; after it, once the engine has accepted the line,
//     the four -offline code sites of hook_sites.hpp. If they can't be written, the game is closed.
// The map and mode come from the stock -level, -region and -gametype. -region must be on the line: the
// boot-to-multiplayer arm the first site redirects only runs with it.

#include <cstdint>

#include "log_sink.hpp"

namespace echo::maploader {

// CR15Game's vtable. Slot 0 = CLI.APPLY; slot 2 = the syntax builder (game, syntax), which the game calls
// through the vtable and then parses the line against; CLI.APPLY bails when that returns non-zero.
inline constexpr std::uint32_t kRvaGameVtable = 0x16D0FB0u;
inline constexpr std::uint32_t kRvaCliApply = 0x116720u;
inline constexpr std::uint32_t kRvaBuildArgSyntax = 0xFEA00u;
inline constexpr std::size_t   kSlotCliApply = 0;
inline constexpr std::size_t   kSlotBuildArgSyntax = 2;

// The builder registers every stock switch as AddArgSyntax(syntax, name, min, max, 0) then
// AddArgHelpString(syntax, name, help); a bare switch is min = max = 0 (e.g. -noovr).
inline constexpr std::uint32_t kRvaAddArgSyntax = 0xD31B0u;
inline constexpr std::uint32_t kRvaAddArgHelpString = 0xD30D0u;

inline constexpr std::uint32_t kGameFlagsOff = 0x7AE0u;
inline constexpr std::uint64_t kNotInVrBit = 0x100000ull;

// Whether the build, both slots and every byte this needs are stock; each difference is logged. Writes nothing.
bool verify_offline_launch(std::uintptr_t image_base, const LogSink& log);

// Verifies again, then takes both slots or neither.
bool arm_offline_launch(std::uintptr_t image_base, LogSink log);

// Whether the game's own command line asks for an offline start into a map: -offline, -region and -level are all there.
// The editor's Play passes them. Stock Echo VR refuses a line with -offline, so no normal start has it.
bool offline_launch_requested();

// Whether the code sites are written, so this game cannot reach a server.
bool offline_launch_applied() noexcept;

}  // namespace echo::maploader
