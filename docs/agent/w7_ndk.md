# Android build tools (scripts on Quest)

With Google's Android NDK on this PC a Quest export builds the map's scripts, its game mode's rules graph and changes to stock scripts into the headset pack. Without the NDK it leaves them out, and it always leaves out a script with a node no Quest script uses. `quest_report.preflight` lists each one as `QP.PC_ONLY_SCRIPT` before the export; the report has a `QS.F4.SCRIPT_DROPPED` or `QS.F4.EDIT_PC_ONLY` entry for it (docs/QUEST_SCRIPTS.md). No script has run on a headset yet: tell the user to try the map on one.

## Reading the state
- `find {"kind":"android_tools"}` / `describe {"id":"android_tools"}`: one entity, id `android_tools`.
  - `ready`, `status`: whether a Quest export can build scripts, and the sentence Settings shows.
  - `folder`, `version`, `source`: the NDK that would be used. `source` is "EchoConstruct's own copy", "the folder you chose" or "found on this computer". The editor's own copy is used first, then the chosen folder, then `ANDROID_NDK_ROOT`, `ANDROID_NDK_HOME` and Android Studio's SDK.
  - `editor_copy`: the copy EchoConstruct downloaded (the only one it can remove); empty when there is none.
  - `download`, `download_mb`, `download_from`, `licence`, `installs_to`: what the editor would fetch, from where, and the folder it would unpack into. `download_mb` 0 means this version cannot download yet; the user then installs the NDK by hand and you set `chosen_folder`.

## What you can set
- `set_fields {"id":"android_tools","fields":{"chosen_folder":"<folder>"}}`: use an NDK the user already has. The folder must hold `toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe` (the folder one level above an unpacked NDK is accepted too); anything else is refused with `E_FIELD_RANGE` and the earlier choice stays. `""` clears it.
- `set_fields {"id":"android_tools","fields":{"ask_user":"install"}}`: opens the editor's own dialog, which tells the user what is downloaded, its size, from where, to where, and asks them to accept Google's terms. The download starts only when the user clicks there. You cannot start it, accept the terms, or skip the dialog.
- `{"ask_user":"remove"}`: opens the editor's confirmation for removing `editor_copy`. Only the user's click deletes it, and only that folder. Refused when there is no editor copy: tools found elsewhere are the user's own.
- A Quest export that stopped for want of the tools offers the same dialog through Check map's fix `install_android_toolchain`.

After asking, read `ready` again; say plainly that you are waiting for the user's answer in the dialog.
