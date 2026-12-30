# Contributing

This guide is for people and for coding agents. Small, tested changes land fastest. Nobody promises that an issue or a
pull request gets an answer: see [Report a problem](README.md#report-a-problem).

## Rules

- No game data in the repo: no extracted assets, packages, textures, models, logs or captures from Echo VR.
  Tests that need game data read it from the user's install via `-Corpus` / `ECHO_CORPUS`.
- Privacy: no user names, account ids, tokens, machine names or absolute local paths in code, docs, tests or logs.
  `tools/privacy_check.py` checks them.
- Never overwrite a user's DLLs. Anything that replaces a file in the game folder must ask, and rename the
  original to `.bak`.
- Do not hard-code locations or tools: discover them (registry, vswhere, PATH) or take a parameter.
- Do not claim ownership of Echo VR assets or formats (see [NOTICE](NOTICE)).
- Never commit secrets or `config.json`.

## Build

Requirements: Visual Studio 2022 Build Tools (MSVC, Windows SDK with DXR), CMake, Ninja, Python 3.

    cmake -S . -B build -G Ninja
    cmake --build build

`tools/build.ps1` wraps the same steps. Shaders compile at build time. Use a separate build directory per
working copy or task.

## Tests

    ninja -C build echo_tests
    tools\run_tests.ps1 -BuildDir build -Changed

[docs/TESTING.md](docs/TESTING.md) has the rest. The whole suite is small and stays under 10 minutes: run the tests
that cover your change, and add a case only where a break would lose work or ship a broken map.

## Code style

C++20, MSVC with `/W4 /WX /permissive-`: warnings are errors. Keep code simple and readable, comments short and
only where the reason is not obvious. Match the style of the file you edit. Follow the layer rules (lower modules
never include upper ones).

## Where things live

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Sources are in `src/<module>/`, tests in `tests/`, tools in
`tools/`, the interface contracts in `design/contracts/`, the game-side plugin in `loader/`.

## Add a component editor

Component editors register with the inspector framework. The API is the single header
`src/shell-ui/include/ui/inspect.hpp` (framework-free registry and contexts in `src/shell-ui/`, drawing in
`src/shell-ui/app/`). Put each editor in `src/shell-ui/app/editors/<component>.cpp`; these are collected into an
object library so their static registrations are not dropped by the linker. Expose fields that are reasonably
editable; do not expose identity fields such as ids. Try the editor on a real map, with undo and a reload.

## Add a format codec

1. Add `src/codecs/<name>.cpp` and `src/codecs/include/echo/codecs/<name>.hpp`: a decode to a typed struct and an
   encode back to bytes.
2. Add a suite `tests/<name>_main.cpp` ([docs/TESTING.md](docs/TESTING.md)).
3. The test must prove a round trip: decode, encode, and compare bytes with the original (use fixtures you
   generate; never commit game files; the game-data run reads `-Corpus`). Cover malformed input.
4. Add a note in `docs/formats/<name>.md`.

## For AI agents

- Work in your own git worktree and build directory per task.
- Never launch the game or a visible window; GPU work only through `tools/run_tests.ps1`.
- Land small changes. Never push; leave the branch for the maintainer.
- Keep commits free of game files and local paths.
