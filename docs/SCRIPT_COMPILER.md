# The script compiler

Before EchoConstruct builds a map's scripts for Quest, it uses the **MSVC v14.38 C++ compiler** and the
**Windows 11 SDK** from the free **Visual Studio 2022 Build Tools**. PC maps don't need it: their scripts
go into the map as steps that the map loader runs.

- **Who needs it:** only people who export maps with scripts for Quest. Players don't, and everything
  else in the editor works without it.
- **Why exactly 14.38:** each compiler version turns the same C++ into different machine code. The
  editor's scripts were checked against the game's own (567 of 567 modules) using 14.38 output,
  so a newer compiler is not used in its place. Any 14.38 build number works (14.38.33130,
  14.38.33135, ...), and it installs next to any other compiler you have.
- **Why the Windows SDK too:** script DLLs use no C runtime, and today's build reads nothing from
  the SDK. It is installed anyway so that a clean computer has everything the compiler and linker
  could need (its kernel32 and UCRT libraries); a computer that already had the SDK could not show
  whether it is needed.

## Checking

The editor checks on every launch, in the background. The status bar shows **Script compiler**
when it is ready and **No script compiler** when it is not; click it for details. The same
section is in **Settings > Script compiler**, with **Check again**.

## Installing from the editor

**Settings > Script compiler > Install for me...** (or the setup page, Help > Setup). The dialog says
what will happen and asks you to accept Microsoft's licence terms first. Then the editor:

1. downloads Microsoft's Build Tools installer (`vs_BuildTools.exe`) from Microsoft,
2. checks its digital signature is valid and from Microsoft Corporation, and refuses to run it if not,
3. runs it with two components, `Microsoft.VisualStudio.Component.VC.14.38.17.8.x86.x64`
   ("MSVC v143 - VS 2022 C++ x64/x86 build tools (v14.38-17.8)") and
   `Microsoft.VisualStudio.Component.Windows11SDK.22621` ("Windows 11 SDK (10.0.22621.0)"), in Microsoft's passive mode:
   Windows asks for administrator permission and Microsoft's own window shows the progress,
4. checks for the compiler again.

If Visual Studio 2022 Build Tools is already installed, the components are added to it (after
updating it if it is older than 17.8). About 3-4 GB of disk space.

## Installing by hand

If neither Visual Studio 2022 nor its Build Tools is installed:

1. Open PowerShell as administrator (Start menu, type PowerShell, right-click it, Run as administrator).
2. Run this command:

       winget install --id Microsoft.VisualStudio.2022.BuildTools --exact --override "--passive --wait --norestart --add Microsoft.VisualStudio.Component.VC.14.38.17.8.x86.x64 --add Microsoft.VisualStudio.Component.Windows11SDK.22621"

If Visual Studio 2022 or its Build Tools is already installed:

1. Open Visual Studio Installer from the Start menu.
2. If it offers Update (anything older than 17.8), click Update and wait for it.
3. Click Modify, open Individual components, search for 14.38, tick
   **MSVC v143 - VS 2022 C++ x64/x86 build tools (v14.38-17.8)**, then search for 22621, tick
   **Windows 11 SDK (10.0.22621.0)**, and click Modify.

Afterwards click **Check again** in Settings > Script compiler, or restart EchoConstruct. Nothing
else needs setting up. The editor shows these steps too, with a Copy button.

## What the messages mean

| Message | Meaning |
|---|---|
| Script compiler ready (MSVC 14.38.x) | Scripted maps can be exported. |
| this computer has MSVC 14.4x, but scripts need MSVC 14.38 | A different compiler version is installed. Add 14.38 next to it. |
| Visual Studio is here, but without its C++ compiler | Add the components above to that Visual Studio. |
| Microsoft's C++ Build Tools are not on this computer | Install them (either way above). |
| Could not check for the script compiler | The Visual Studio locator (vswhere) failed; the message says how. |
