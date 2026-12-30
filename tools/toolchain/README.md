# Script compiler (what map authors need to install)

EditorMk2 compiles each scripted map's scripts into a small DLL. That needs one thing from
Microsoft: the **MSVC v14.38 compiler** from the free **Visual Studio 2022 Build Tools**.

- **Who needs it:** only authors who build maps that have scripts. Players don't need it, and
  neither do maps without scripts.
- **Why 14.38 exactly:** the stock-script equivalence evidence was measured on that compiler.
  A newer MSVC is not used in its place.
- **Nothing else is needed.** Script modules are freestanding (no C runtime, no Windows SDK),
  so only `cl.exe` and `link.exe` from the toolset are used.

## Installing

The editor itself checks on every launch and offers **Settings > Script compiler > Install for me...**:
after the user accepts Microsoft's licence it downloads the bootstrapper, refuses it unless its
Authenticode signature is valid and from Microsoft Corporation, and runs it `--passive` with only the
14.38 component (`echo::script::install_script_toolchain`). The user-facing steps are in
[docs/SCRIPT_COMPILER.md](../../docs/SCRIPT_COMPILER.md).

The EditorMk2 installer offers "Script compiler (MSVC 14.38)" and runs
`install_script_compiler.ps1` silently. It needs admin rights, downloads 1-2 GB from
Microsoft, and takes a few minutes. By hand, on a machine with neither Visual Studio 2022 nor its
Build Tools, from an administrator PowerShell:

    winget install --id Microsoft.VisualStudio.2022.BuildTools --exact --override "--quiet --wait --norestart --add Microsoft.VisualStudio.Component.VC.14.38.17.8.x86.x64"

If Visual Studio 2022 or its Build Tools is already installed, open Visual Studio Installer,
choose Update if it is older than 17.8, then choose Modify, go to
Individual components, tick **MSVC v143 - VS 2022 C++ x64/x86 build tools (v14.38-17.8)**, and
choose Modify.

## How the editor finds it

`echo::script::find_script_toolset()` asks `vswhere` for every Visual Studio instance and picks
`VC\Tools\MSVC\14.38.*\bin\Hostx64\x64`. If none has it, a scripted build blocks with
`SCR.TOOLCHAIN.MISSING`, and the message gives the steps above. Nothing needs configuring.

## Checking it

    mod_load --toolchain <corpus>\StreamingScriptWin10 <work-dir>
    mod_load --differential <corpus> <work-dir> [--all]

The first runs discovery, the no-toolchain controls, `pe_validate` over the stock modules and its
must-fail controls, and a freestanding build. The second compares stock and rebuilt `next_node` on
the CPU for the 261 gamemode scripts, or for all 567 with `--all`.
