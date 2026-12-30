# Script modules for the Quest build (Android NDK)

**A Quest export builds a map's own scripts into its headset pack; the headset needs EVR-Runtime to open them.** The app builds the name `lib<hash>.so` and makes one `dlopen` call with it; it never looks at the
module bytes in a package. If that call fails, the script's `Attach` fails and the level load is aborted. The app ships 465 such
libraries. EVR-Runtime also opens the libraries inside a map's pack. `quest::app_runs_map_scripts()` is the one switch for that:
on, and off with `ECHO_QUEST_MAP_SCRIPTS=0`. No headset has run such a pack yet. The build described below, the value patches,
the rebuilt scripts and the rebuilt level loaders need the NDK. Without it, or with the switch off, `leave_out_pc_only`
(src/shell-ui/quest_pc_only.cpp) takes them out, and a map whose other rooms are
sub-levels (a lobby) gets a Quest version only in the place of the level it was copied from, where the game's own loader fits.

A graph with a node class that no Quest script binds (`quest::missing_step`) is left out in every case, with the zones only it
listens to. Rows of a script neither the app nor the pack has never leave the export. The user's own things are named one by one, before the export
(`QP.PC_ONLY_SCRIPT`) and in its report (`QS.F4.SCRIPT_DROPPED`, `QS.F4.EDIT_PC_ONLY`).

The Quest build of Echo VR runs the same node graphs as the PC build, compiled for arm64. It loads a
script as `lib<hash>.so` from the APK's native library folder (`dlopen`), looks up `setup_bindings`
(`dlsym`) and calls it with its `EXECUTION_BINDINGS` table. The 35 slots a module fills,
their offsets, the `<CLASS>::Bind` lookups by type hash and the `EXECUTION_THREAD` / `EXECUTION_GRAPH`
layouts are the ones the generator already emits: the layouts use only fixed-width integers,
pointers and `bool`, so they come out the same under LP64 (Android) as under LLP64 (Windows), and
the emitted `static_assert`s hold on both.

So the emitted TU is not changed for Android. `build_script_so` (src/scripting/build.cpp) compiles it
with the NDK's clang:

- `--target=aarch64-linux-android29 -std=c++20 -O2 -fPIC -fno-exceptions -fno-rtti -fvisibility=hidden`;
- a forced-include header maps the two MSVC spellings: `__declspec(dllexport)` becomes default
  visibility (everything else stays hidden) and `__declspec(noinline)` stays noinline;
- `-shared -nostdlib++ -Wl,--no-undefined -Wl,-z,text`, no debug info, no build id. The module links
  libc / libm / libdl and nothing else, like the shipped Quest scripts.

`elf_validate` then requires an ELF64 little-endian AArch64 shared object that exports exactly one
function, `setup_bindings`, pointing into an executable section, with no other `DT_NEEDED` than
libc.so / libm.so / libdl.so and no text relocations. `find_ndk_toolset` takes the NDK folder, or
finds it through `ANDROID_NDK_ROOT`, `ANDROID_NDK_HOME`, then the newest `<SDK>/ndk/<version>` under
`ANDROID_HOME`, `ANDROID_SDK_ROOT` or Android Studio's default SDK folder.

## Check

`script_ndk` builds checked-in authored graphs through the editor's own path (`parse_graph` ->
`generate` -> `build_script_so`) and then runs four controls on the first one. Each control must be
refused for its own reason:

| control | change | refused by |
|---|---|---|
| rename | `setup_bindings` renamed in the source | `SCR.BUILD.ELF_EXPORTS` |
| export | a second exported function | `SCR.BUILD.ELF_EXPORTS` |
| import | a call to a function no allowed library defines | `SCR.BUILD.NDK_FAILED` (`--no-undefined`) |
| machine | the built image's `e_machine` set to x86-64 | `SCR.BUILD.ELF_INVALID` |

    cmake --build build --target script_ndk
    build\script_ndk tools/script-harness/catalog data/script_exit_pins.tsv <work> [--ndk <ndk>] ^
        tests/script_drive/delay_print.graph tests/script_drive/tick_every30.graph ^
        data/templates/graphs/round_timer.graph data/templates/graphs/teleport.graph ^
        data/templates/graphs/first_to_n.graph tests/data/script_scenarios/import_80461e04_edit.graph

It ends with `NDK-OK`. `--mutate rename|export|import|machine` builds the first graph with that
control applied and runs no others: the run must exit 1 with an `NDK-FAIL: <code>` line (the
must-fail form). `script_ndk` is `echo_not_test`, like `script_emit`: the gate machine has no NDK.

Measured with NDK 27.2.12479018: all six graphs above build (17-25 KB each), with no compiler
warnings. `llvm-readelf` shows `DT_NEEDED` libm / libdl / libc, the imports `__cxa_finalize` and
`__cxa_atexit`, and the export `setup_bindings`, the same shape as the shipped Quest scripts. All
four controls are caught.

## Not covered

This is a build check. It does not run a module on a headset. The Quest engine is a different build
from the PC one, so a class's port names can differ: `Bind` resolves ports by name, and a port the
Quest engine does not know may be left unset. A graph meant for the Quest needs a test on a headset.
