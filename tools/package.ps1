# Makes the release zip and checks it. Exit 0 and a last line RELEASE READY only when every check passed.
#   tools\package.ps1 -BuildDir <dir> -Corpus <game corpus> [-OutDir <dir>] [-Previous <old zip>] [-Jobs 2] [-SkipBuild]
# It builds a Release EchoConstruct with Visual Studio 2022 (hidden, at Idle priority), installs its runtime layout into
# <OutDir>\stage, writes MANIFEST.txt (sha256 of every file), runs check_package.ps1 on the folder and on the zip,
# package\package_report.py (pages, licences, file list against -Previous) and verify_package.ps1 (starts it from an
# empty folder with empty settings). The version comes from CMakeLists.txt.
#   -Version <v>      another version than CMakeLists.txt says; GitHub's build takes it from next_version.ps1
#   -QuestData <dir>  the map verify_package.ps1 makes is exported for Quest too, and quest_export_verify checks it
#   -SkipBuild        <BuildDir> is a finished release build already
#   -NoGameData       instead of -Corpus, for a PC without the game's files or a graphics card (.github\workflows\build.yml):
#                     leaves out only the checks that need them, names them, and never says RELEASE READY;
#                     check_built_zip.ps1 does them later
#   -Toolset <v>      the compiler tools; when these aren't installed, the newest ones of Visual Studio 2022
#   -Draft <folder>   tries all this on an installed copy of any build; nothing stops it and the zip says draft
# The zip is <OutDir>\EchoConstruct-<version>-win64.zip (OutDir defaults to <BuildDir>\out); neither folder may be
# inside the source tree. Nothing is uploaded, tagged or published.
param(
  [Parameter(Mandatory = $true)][string]$BuildDir,
  [string]$Corpus = "",
  [string]$QuestData = "",
  [string]$OutDir = "",
  [string]$Previous = "",
  [int]$Jobs = 2,
  [switch]$SkipBuild,
  [switch]$NoGameData,
  [string]$Toolset = "14.38",
  [string]$Draft = "",
  [string]$Version = ""
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression.FileSystem

$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$BuildDir = [IO.Path]::GetFullPath($BuildDir)
$OutDir = if ($OutDir) { [IO.Path]::GetFullPath($OutDir) } else { Join-Path $BuildDir "out" }
foreach ($dir in $BuildDir, $OutDir) {
  if (($dir.TrimEnd('\') + '\').StartsWith($repo.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
    throw "$dir is inside the source tree ($repo); pass a build/output folder outside it."
  }
}
$cmakeLists = [IO.File]::ReadAllText((Join-Path $repo "CMakeLists.txt"))
if ($cmakeLists -notmatch '(?m)^set\(ECHO_RELEASE_VERSION "([0-9]+\.[0-9]+\.[0-9]+)"\)') { throw "CMakeLists.txt sets no ECHO_RELEASE_VERSION" }
if (-not $Version) { $Version = $Matches[1] }
if ($Version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw "-Version $Version is not a number like 1.0.1" }
if ($Previous -and -not (Test-Path -LiteralPath $Previous -PathType Leaf)) { throw "-Previous $Previous is not a file." }
# check_package checks the shipped fits against the game corpus; refuse here rather than after the build.
if ($NoGameData) {
  if ($Corpus -or $QuestData) { throw "-NoGameData goes without -Corpus and -QuestData." }
  $gameFiles = @{ NoGameData = $true }
} else {
  if (-not $Corpus) { throw "give -Corpus <game corpus>; check_package needs it to check the shipped lighting fits." }
  $Corpus = [IO.Path]::GetFullPath($Corpus)
  if (-not (Test-Path -LiteralPath $Corpus -PathType Container)) { throw "-Corpus $Corpus is not a folder." }
  $gameFiles = @{ Corpus = $Corpus }
}

if (-not $Draft) {
  $parts = "CMakeLists.txt", "cmake", "data", "docs", "loader", "registry", "src", "third_party", "tools"
  $loose = @(& git -C $repo status --porcelain -- @parts)
  if ($LASTEXITCODE -ne 0) { throw "git status failed in $repo" }
  if ($loose.Count) { throw "a release is built from committed files only; not committed in ${repo}:`n$($loose -join "`n")" }
}
& python -I (Join-Path $PSScriptRoot "third_party_notices.py") --check
if ($LASTEXITCODE -ne 0) { throw "the licence notices are out of date" }

# VS 2026 (18.x) does not build this tree yet, so the toolchain is pinned to 2022 and never falls back. Releases use its
# 14.38 tools (vcvars_ver below); vcvars alone takes the newest ones installed.
function Find-Vcvars2022 {
  $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
  if (-not (Test-Path -LiteralPath $vswhere)) {
    throw "vswhere.exe not found at $vswhere. Install Visual Studio 2022 with 'Desktop development with C++'."
  }
  $install = & $vswhere -products * -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -latest -property installationPath
  if (-not $install) {
    throw "Visual Studio 2022 (17.x) with the x64 C++ tools is required and was not found. Newer versions (VS 2026) are not used."
  }
  $vcvars = Join-Path $install "VC\Auxiliary\Build\vcvars64.bat"
  if (-not (Test-Path -LiteralPath $vcvars)) { throw "vcvars64.bat missing from $install; repair the VS 2022 C++ workload." }
  return $vcvars
}

function Invoke-HiddenIdle([string]$bat) {
  $p = Start-Process -FilePath "cmd.exe" -ArgumentList "/c", "`"$bat`"" -WindowStyle Hidden -PassThru
  $p.PriorityClass = "Idle"
  $p.WaitForExit()
}

$stageRoot = Join-Path $OutDir "stage"
$stage = Join-Path $stageRoot "EchoConstruct"
$log = Join-Path $OutDir "package_build.log"
$vcvarsLog = Join-Path $OutDir "package_vcvars.log"
$rcFile = Join-Path $OutDir "package_build.rc"
$bat = Join-Path $OutDir "package_build.bat"
New-Item -ItemType Directory -Force -Path $BuildDir, $OutDir | Out-Null
. (Join-Path $PSScriptRoot 'scratch_guard.ps1')
$refused = Clear-ScratchFolder $stageRoot
if ($refused) { throw $refused }
Remove-Item -LiteralPath $rcFile -ErrorAction SilentlyContinue

function Invoke-BuildAndInstall {
  $vcvars = Find-Vcvars2022
  # check_package runs bake_calib_tests and lighting_ship_tooling_tests from -BuildDir to check the fits, so a
  # stale copy of either would check them with another build's rules.
  $targets = "echo_editor script_check mod_load make_kits make_templates EchoMapLoader bake_calib_tests"
  if (-not $NoGameData) { $targets += " lighting_ship_tooling_tests" }
  $tools = Join-Path (Split-Path $vcvars) "..\..\Tools\MSVC\$Toolset*"
  $vcvarsFlag = if (Test-Path -Path $tools) { "-vcvars_ver=$Toolset" } else { "" }
  if ($QuestData) { $targets += " quest_export_verify" }
  $steps = @()
  if (-not $SkipBuild) {
    $steps += "cmake -S `"$repo`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=Release -DECHO_DEV_PATHS=OFF -DECHO_BUILD_VERSION=$Version >> `"$log`" 2>&1 || goto done"
    $steps += "cmake --build `"$BuildDir`" --target $targets -j $Jobs >> `"$log`" 2>&1 || goto done"
  }
  $steps += "cmake --install `"$BuildDir`" --prefix `"$stage`" --component runtime >> `"$log`" 2>&1 || goto done"
  # vcvars can exit non-zero after a harmless warning, so the compiler on PATH is the test; its output goes to
  # its own file because a child it starts can still hold its redirect open.
  $lines = @("@echo off", "call `"$vcvars`" $vcvarsFlag > `"$vcvarsLog`" 2>&1", "where cl.exe > `"$log`" 2>&1 || goto done") + $steps + @(":done", "> `"$rcFile`" echo rc=%ERRORLEVEL%")
  [IO.File]::WriteAllLines($bat, $lines)
  Write-Output "building ($targets) with $vcvars $vcvarsFlag; log $log"
  Invoke-HiddenIdle $bat
  $rc = if (Test-Path -LiteralPath $rcFile) { (Get-Content -LiteralPath $rcFile -Raw).Trim() } else { "rc=missing" }
  if ($rc -ne "rc=0") {
    Get-Content -LiteralPath $log -Tail 30 | ForEach-Object { Write-Output "  $_" }
    throw "build/install failed ($rc); see $log"
  }
}

if ($Draft) {
  New-Item -ItemType Directory -Force -Path $stageRoot | Out-Null
  Copy-Item -LiteralPath $Draft -Destination $stage -Recurse -Container
  Remove-Item -LiteralPath (Join-Path $stage "MANIFEST.txt") -ErrorAction SilentlyContinue
} else {
  if ($SkipBuild) {
    $cache = [IO.File]::ReadAllText((Join-Path $BuildDir "CMakeCache.txt"))
    foreach ($setting in "ECHO_DEV_PATHS:BOOL=OFF", "CMAKE_BUILD_TYPE:STRING=Release") {
      if ($cache -notmatch "(?m)^$setting\s*$") { throw "$BuildDir is not a release build (it lacks $setting). Run this without -SkipBuild." }
    }
  }
  Invoke-BuildAndInstall
}
$built = (Get-Item -LiteralPath (Join-Path $stage "EchoConstruct.exe")).VersionInfo.ProductVersion
$failed = New-Object System.Collections.Generic.List[string]
function Confirm-Step([string]$what) {
  if ($LASTEXITCODE -eq 0) { return }
  if (-not $Draft) { throw $what }
  $failed.Add($what)
}
if ($built -ne $Version) { $global:LASTEXITCODE = 1; Confirm-Step "EchoConstruct.exe says version '$built', CMakeLists.txt says $Version" }

$packageReport = Join-Path $PSScriptRoot "package\package_report.py"
& python -I $packageReport --strip-notes $stage
Confirm-Step "the writers' comments could not be taken out of the pages"
& python -I (Join-Path $PSScriptRoot "package\release_clean.py") $stage
Confirm-Step "the notes about the game's program and our work could not be taken out of the tables"

# A verdict that wasn't given for this build's code makes the editor compile that script on the user's PC while exporting.
$verdictTables = @(Get-ChildItem -LiteralPath $stage -Recurse -File -Filter "lift_verdicts.tsv" | Get-FileHash -Algorithm SHA256 | Sort-Object Hash -Unique)
$global:LASTEXITCODE = [int]($verdictTables.Count -ne 1)
Confirm-Step "the package needs one table of script verdicts (lift_verdicts.tsv), the same wherever it stands; found $($verdictTables.Count)"
if (-not $NoGameData) { foreach ($table in $verdictTables) {
  & (Join-Path $BuildDir "mod_load.exe") --lift-oracle $Corpus (Join-Path $repo "tools\script-harness\catalog") (Join-Path $repo "data\script_exit_pins.tsv") `
    (Join-Path $OutDir "script_verdicts") --judge-raw --jobs 5 --fingerprints $table.Path | Select-String "^(CHANGED|FAIL|LIFT-FINGERPRINTS)" | ForEach-Object { $_.Line }
  Confirm-Step "the shipped script verdicts were not given for this code; run tools\scripts\census_cycle.py --write-census, commit the tables and build again"
} }

$check = Join-Path $PSScriptRoot "check_package.ps1"
& $check -WriteManifest -Path $stage -Version $Version
& $check -Path $stage -BuildDir $BuildDir @gameFiles
Confirm-Step "the staged package fails its check; nothing was zipped"

$name = "EchoConstruct-$Version-win64" + $(if ($Draft) { "-draft" })
$zip = Join-Path $OutDir "$name.zip"
& $check -WriteZip $zip -Path $stage
& $check -Path $zip -BuildDir $BuildDir @gameFiles
Confirm-Step "the zip fails its check: $zip"

$questCheck = if ($QuestData) { "-QuestData", $QuestData, "-Checker", (Join-Path $BuildDir "quest_export_verify.exe") } else { @() }
$report = @($zip, "--out", (Join-Path $OutDir "$name-files.txt"))
if ($Previous) { $report += @("--previous", $Previous) }
& python -I $packageReport @report
Confirm-Step "the pages or licences of the zip have a problem"
if (-not $NoGameData) {
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "verify_package.ps1") -Zip $zip -Corpus $Corpus @questCheck
  Confirm-Step "the zip does not work from an empty folder"
}

$sha = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
[IO.File]::WriteAllText((Join-Path $OutDir "SHA256SUMS.txt"), "$sha  $name.zip`n")
Write-Output ("PACKAGE {0} ({1:N0} bytes, sha256 {2})" -f $zip, (Get-Item -LiteralPath $zip).Length, $sha)
if ($NoGameData) {
  Write-Output "SKIPPED  script verdicts against the game's scripts (mod_load --lift-oracle)"
  Write-Output "SKIPPED  lighting fits against the game's light maps (lighting_ship_tooling_tests --gather-digest)"
  Write-Output "SKIPPED  the zip started from an empty folder, a first map saved and exported (verify_package.ps1)"
}
if ($failed.Count) { $failed | ForEach-Object { Write-Output "DRAFT FAILS: $_" }; exit 1 }
Write-Output $(if ($Draft) { "DRAFT PASSES" } elseif ($NoGameData) { "BUILT, GAME DATA CHECKS SKIPPED" } else { "RELEASE READY" })
exit 0
