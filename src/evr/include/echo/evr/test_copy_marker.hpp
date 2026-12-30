#pragma once
// The file that marks EchoConstruct's own test copy of the game. It lies beside the copy's echovr.exe and nowhere else.
// Two things depend on it: src/evr deletes only a folder that has it, and the map loader's test mode starts only with it.
// Standard library only: the loader includes this too.

#include <string_view>

namespace echo::evr {

inline constexpr std::wstring_view kTestCopyMarkerName = L"echoconstruct-test-copy.txt";
// The whole file, byte for byte.
inline constexpr std::string_view kTestCopyMarkerText =
    "EchoConstruct test copy 1\n"
    "EchoConstruct made this copy of the game to try maps in, and deletes it. Keep nothing of your own here.\n";

}  // namespace echo::evr
