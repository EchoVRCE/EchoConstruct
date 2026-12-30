# The single command that builds EditorMk2.
#
#   tools\build.ps1              configure (if needed) + build
#   tools\build.ps1 -Clean       delete the build directory first (what repro-build measures)
#   tools\build.ps1 -Target x    build one target, e.g. linkprobe-assembler
#
# 01 s10.1 pins the toolchain: CMake >= 3.25 + Ninja + MSVC, /std:c++20 /W4 /WX /permissive- /EHsc.
# Ninja and cl are reached through vcvars64.bat rather than assumed on PATH, because the product
# toolchain must be the one that ran, not whatever the shell happened to inherit.
[CmdletBinding()]
param(
  [string] $VcVars    = "",
  [string] $BuildDir  = "",
  [string] $Config    = "RelWithDebInfo",
  [string] $Target    = "",
  [switch] $Clean
)

$ErrorActionPreference = "Stop"
# $PSScriptRoot is empty when this file is invoked by a relative -File path, which is exactly how a
# control worktree runs it. Resolve the script's own location instead of trusting it.
$here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Definition }
$root = (Resolve-Path (Join-Path $here "..")).Path
if (-not $BuildDir) { $BuildDir = Join-Path $root "build" }

if (-not $VcVars) { $VcVars = "$(& (Join-Path $PSScriptRoot 'find_vcvars.ps1'))" }
if (-not $VcVars -or -not (Test-Path $VcVars)) {
  Write-Host "[build] NOT-RUN - the PRODUCT toolchain (MSVC) is unavailable at '$VcVars'."
  exit 2
}

if ($Clean -and (Test-Path $BuildDir)) {
  . (Join-Path $PSScriptRoot 'scratch_guard.ps1')
  $refused = Get-KeptFolderConflict $BuildDir
  if (-not $refused -and -not (Test-Path (Join-Path $BuildDir 'CMakeCache.txt'))) { $refused = "$BuildDir holds no CMakeCache.txt, so it is not a build folder" }
  if ($refused) { Write-Host "[build] REFUSED -Clean: $refused. Nothing was deleted."; exit 2 }
  Remove-Item -Recurse -Force $BuildDir
}
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null
$BuildDir = (Resolve-Path $BuildDir).Path

$targetArg = if ($Target) { "--target `"$Target`"" } else { "" }
$bat = Join-Path $BuildDir "build.bat"
@(
  '@echo off',
  "call `"$VcVars`" >nul || exit /b 3",
  "cmake -S `"$root`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Config || exit /b 4",
  "cmake --build `"$BuildDir`" $targetArg || exit /b 5"
) | Out-File -Encoding ascii $bat

& cmd /c "`"$bat`""
$rc = $LASTEXITCODE
if ($rc -ne 0) { Write-Host "[build] FAIL (exit $rc)"; exit $rc }
Write-Host "[build] OK - $BuildDir"
exit 0
