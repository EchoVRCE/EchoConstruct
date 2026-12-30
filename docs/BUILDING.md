# Building EchoConstruct

## Requirements

- Windows 10 or 11, x64, a GPU with DXR to run bake and render tests.
- Visual Studio 2022 (Build Tools, Community or Professional) with the C++ workload and a Windows SDK that includes
  DXR headers. Supported compilers: MSVC 19.30-19.49 (toolsets 14.3x and 14.4x); releases are built with 14.38.
- CMake, Ninja and Python 3 on PATH.
- For the map loader (`EchoMapLoader`, `EvrMapLoader`, `maploader_host_test`): Rust 1.85 or newer from https://rustup.rs. It
  builds the part that checks a map's own scripts. The editor builds without it (`--target echo_editor`); the loader's targets
  then stop and say so. Players and map makers need no Rust: they get the finished DLL.
- Optional: Blender (blend import tests), Visual Studio 2022 C++ tools (compiled scripts).

The build discovers tools (vswhere, registry, PATH); nothing is hard-coded to a machine. Run from a console where the
VS 2022 environment is loaded (`vcvars64.bat`), or use `tools\build.ps1`, which loads it.

## Configure and build

    cmake -S . -B build -G Ninja
    cmake --build build

Use a separate build directory for each working copy or task. Warnings are errors (`/W4 /WX`) on the supported
compilers. Shaders compile as part
of the build. The CMake target for the editor is `echo_editor`; its output is `EchoConstruct.exe`.

Build one thing: `cmake --build build --target <name>`, for example a test target from `tests\tests.cmake`.

## Compiler versions

Configure checks the compiler. MSVC older than 19.30 stops with a message naming Visual Studio 2022. A newer MSVC
(19.50 and later, Visual Studio 2026) configures with a warning and builds without `/WX`, because it adds warnings
this tree has not been checked against. Set `-DECHO_WARNINGS_AS_ERRORS=ON` to see them as errors. Build releases
and changes you will submit with Visual Studio 2022: run its `vcvars64.bat` (add `-vcvars_ver=14.38` to match the
release toolset) in a fresh build directory. With several Visual Studio versions installed, `tools\build.ps1`
picks Visual Studio 2022 through vswhere.

## EchoLoader

Maps run through EVR-Runtime, which loads `EvrMapLoader.dll`. EchoLoader (`dbgcore.dll`) is
not packaged (`tools\check_package.ps1` fails a package that has one) and Play does not use it. It still builds for
rollback testing only: `tools\fetch_echoloader.ps1` fetches the pinned upstream source into the git-ignored
`third_party\echoloader\upstream\`, and `-DEMK2_BUILD_ECHOLOADER=ON` builds `<build>\loader\dbgcore.dll` from it.

## Release zip

    powershell -NoProfile -ExecutionPolicy Bypass -File tools\package.ps1 -BuildDir <dir> -Corpus <game corpus> -OutDir <dir> -Previous <last release's zip>

builds a Release configuration, installs the runtime layout, takes the writers' comments out of the pages, writes
`MANIFEST.txt` and makes `EchoConstruct-<version>-win64.zip`, `SHA256SUMS.txt` and the list of files that differ from the last
release. It checks the folder and the zip (`check_package.ps1`), the pages and licences (`package\package_report.py`), and
starts the zip from an empty folder with empty settings (`verify_package.ps1`). `RELEASE READY` on the last line means that
all of it passed. The version is `ECHO_RELEASE_VERSION` in `CMakeLists.txt`, and `docs\RELEASE_NOTES_<version>.md` must exist.
Then follow [CLEAN_MACHINE_CHECKLIST.md](CLEAN_MACHINE_CHECKLIST.md) before giving the zip to anyone.

GitHub builds the download (`.github/workflows/build.yml`). It has no game files, so it runs `package.ps1 -NoGameData`, which leaves out
the checks that need them or a graphics card and says so. Run `tools\check_built_zip.ps1` on that zip before you make it a full release:
it does the rest on a PC with the game's files.

To release: **Actions**, **Build**, **Run workflow** on `main`. It builds, then publishes a pre-release. The last number goes up by itself:
1.0.1 after 1.0.0. For 1.1.0 or 2.0.0, write that number in `CMakeLists.txt` and add its release notes first. Untick **Publish** for a try.

The zip's `EvrMapLoader.dll` is the finished file in `loader/prebuilt`, not one from the build.

A developer build (`ECHO_DEV_PATHS=ON`) can't be packaged: its programs hold paths of the build PC. `-Draft <installed copy>`
tries the script on one all the same and lists what fails.

What `check_package.ps1` refuses in the shipped binaries:

- Machine paths. A Release build (`ECHO_DEV_PATHS=OFF`) compiles with `/d1trimfile:<source dir>` and
  `/d1trimfile:<build dir>`, so `__FILE__` (assert messages, the vendored xatlas) holds paths relative to the tree.
  `/d1trimfile` is an undocumented MSVC switch; it is accepted because the compiler is pinned to 14.38, and the
  strings scan is the safety net: any drive path, `\Users\` path, the build PC's user name or the source folder in an exe or
  DLL fails the package. If a newer compiler drops the switch, the scan fails the package rather than shipping paths.
- Game tables. `tools\check_game_tables.py` searches every exe and DLL for the values of the game-derived
  tables that never ship (`tools\package\game_derived.txt`: the stock script graphs' literal ids and the stock
  script positions). The values a binary may hold (recovered names, format keys, stock actor ids the editor addresses)
  are listed with their reasons in `tools\package\game_tables_allow.txt`. It needs Python on the build PC.

## Rules that affect the build

- No game data in the repo, no local paths or user names (`python tools\privacy_check.py`).
- Never commit `config.json`.
- Layer rules apply: lower modules never include upper ones. See [ARCHITECTURE.md](ARCHITECTURE.md).

See also [CONTRIBUTING.md](../CONTRIBUTING.md) and [TESTING.md](TESTING.md).
