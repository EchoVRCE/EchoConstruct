# Checks a release zip the way a clean machine would see it:
#   tools\verify_package.ps1 -Zip <EchoConstruct-<ver>-win64.zip> [-Corpus <game corpus> [-QuestData <dir> -Checker <exe>]] [-Keep]
# Extracts to %TEMP%\EC verify <u-umlaut> <U+0141 and CJK letters> <random> (spaces and letters outside the
# ANSI code page on purpose; the settings folder gets such a name too), then runs
# EchoConstruct.exe --portable-selftest on the hidden desktop with PATH cut to %SystemRoot%\System32;%SystemRoot%
# and the ECHO_*, Visual Studio, Windows SDK and Python variables removed, under the machine-wide GPU lock
# (the selftest creates a D3D12 device), with ECHO_APP_DATA pointed at an empty folder so no settings or game
# install of this PC are seen; it refuses to run when a profile variable was changed. Must-fail arms: each of ui\lucide.ttf, ui\ui_text.tsv, script\script_events.tsv and
# make_kits.exe removed in turn has to turn its own check red, and one deleted data file has to exit 1 naming it.
# Afterwards the program folder must hold no file that was not in the zip.
# With -Corpus the program then does what a new user does first (--selftest-package-walk): kits and starting maps, a blank
# arena, a shape, save, export for PC; with -QuestData for Quest too, and quest_export_verify.exe (-Checker) checks both.
# That takes longest, so it runs in a second extracted copy while the first one goes through the arms above.
# Exit 0 only when every arm behaves. -Keep leaves the extracted folder.
param(
  [Parameter(Mandatory = $true)][string]$Zip,
  [string]$Corpus = "",
  [string]$QuestData = "",
  [string]$Checker = "",
  [switch]$Keep
)
$ErrorActionPreference = "Stop"
$here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Definition }
. (Join-Path $here "hidden_desktop\hidden_desktop.ps1")
. (Join-Path $here "gpu_lock.ps1")
. (Join-Path $here "own_app_data.ps1")

if (-not (Test-Path -LiteralPath $Zip -PathType Leaf)) { Write-Output "VERIFY FAIL: no zip at $Zip"; exit 1 }
if ($QuestData -and -not ($Corpus -and $Checker -and (Test-Path -LiteralPath $Checker -PathType Leaf))) {
  Write-Output "VERIFY FAIL: -QuestData needs -Corpus and -Checker <quest_export_verify.exe>"; exit 1
}
$Zip = (Resolve-Path -LiteralPath $Zip).Path

# U+0141 and two CJK letters lie outside every ANSI code page that has u-umlaut (0xFC), so a path::string()
# conversion anywhere on the run throws. Code points keep the script ASCII for PowerShell 5.1.
$nonAnsi = "{0}ukasz_{1}{2}" -f [char]0x141, [char]0x6D4B, [char]0x8BD5
$folderName = "EC verify {0} {1} {2}" -f [char]0xFC, $nonAnsi, ([guid]::NewGuid().ToString("N").Substring(0, 8))
$extract = Join-Path ([IO.Path]::GetTempPath()) $folderName
$logs = "$extract logs"
New-Item -ItemType Directory -Force -Path $extract, $logs | Out-Null
Add-Type -AssemblyName System.IO.Compression.FileSystem
[IO.Compression.ZipFile]::ExtractToDirectory($Zip, $extract)
$walkExtract = "$extract walk"
if ($Corpus) { [IO.Compression.ZipFile]::ExtractToDirectory($Zip, $walkExtract) }
$exe = Get-ChildItem -LiteralPath $extract -Recurse -Filter "EchoConstruct.exe" | Select-Object -First 1
if (-not $exe) { Write-Output "VERIFY FAIL: the zip holds no EchoConstruct.exe"; exit 1 }
$appDir = $exe.DirectoryName
Write-Output ("extracted to {0}" -f $appDir)
$problem = Get-OwnAppDataProblem $exe.FullName
if ($problem) {
  if (-not $Keep) { Remove-Item -LiteralPath $extract, $walkExtract, $logs -Recurse -Force -ErrorAction SilentlyContinue }
  Write-Output "VERIFY FAIL: $problem"
  exit 1
}

# Variables a developer machine has and a clean one does not; any of them could hide a missing file.
$stripped = '^(ECHO_.*|VCINSTALLDIR|VSINSTALLDIR|VCToolsInstallDir|VCToolsRedistDir|VCToolsVersion|VCIDEInstallDir|' +
            'VisualStudioVersion|VSCMD_.*|DevEnvDir|WindowsSdkDir|WindowsSdkBinPath|WindowsSdkVerBinPath|WindowsSDKVersion|' +
            'WindowsSDKLibVersion|WindowsLibPath|UniversalCRTSdkDir|UCRTVersion|ExtensionSdkDir|INCLUDE|LIB|LIBPATH|' +
            'EXTERNAL_INCLUDE|Framework.*|NETFXSDKDir|CMAKE_.*|PYTHON.*|VIRTUAL_ENV|CONDA_.*|PIP_.*)$'
$savedEnv = @{}
Get-ChildItem Env: | ForEach-Object { $savedEnv[$_.Name] = $_.Value }

function Start-Selftest([string] $label, [string] $dir, [string[]] $flags) {
  $line = Join-CommandLine (@("$dir\EchoConstruct.exe") + $flags)
  return $desktop.Start($line, $dir, (Join-Path $logs "$label.out.txt"), (Join-Path $logs "$label.err.txt"))
}

function Wait-Selftest($process, [string] $label, [int] $seconds) {
  $log = Join-Path $logs "$label.out.txt"
  $err = Join-Path $logs "$label.err.txt"
  try {
    if (-not $process.WaitForExit($seconds * 1000)) {
      $process.Kill()
      return [pscustomobject]@{ Code = -1; Lines = @("selftest did not finish in $seconds s") }
    }
    $code = $process.ExitCode
  } finally { $process.Dispose() }
  $lines = @(Get-Content -LiteralPath $log -Encoding UTF8 -ErrorAction SilentlyContinue) +
           @(Get-Content -LiteralPath $err -Encoding UTF8 -ErrorAction SilentlyContinue)
  return [pscustomobject]@{ Code = $code; Lines = $lines }
}

function Invoke-Selftest([string] $label) {
  return Wait-Selftest (Start-Selftest $label $appDir @("--portable-selftest")) $label 180
}

# The files in a program folder that were not in the zip.
function Get-AddedFiles([string] $dir) {
  $known = @{ "MANIFEST.txt" = $true }
  Get-Content -LiteralPath (Join-Path $dir "MANIFEST.txt") -Encoding UTF8 | ForEach-Object { $c = $_ -split "`t"; if ($c.Count -eq 3) { $known[$c[2]] = $true } }
  Get-ChildItem -LiteralPath $dir -Recurse -File | ForEach-Object { $_.FullName.Substring($dir.Length + 1) } | Where-Object { -not $known.ContainsKey($_) }
}

$verdicts = New-Object System.Collections.Generic.List[string]
$lock = $null
$walking = $null
$desktop = New-Object EchoTools.HiddenDesktop
try {
  Get-ChildItem Env: | Where-Object { $_.Name -match $stripped } | ForEach-Object { Remove-Item -LiteralPath ("Env:" + $_.Name) }
  $env:PATH = "{0}\System32;{0}" -f $env:SystemRoot
  $env:ECHO_APP_DATA = Join-Path $logs "appdata $nonAnsi"   # a clean machine: no settings, so no game install configured
  New-Item -ItemType Directory -Force -Path $env:ECHO_APP_DATA | Out-Null

  $lock = Enter-GpuLock "verify_package"
  if (-not $lock) { Write-Output "VERIFY FAIL: the machine-wide GPU lock stayed busy for 30 min"; exit 1 }
  $env:ECHO_GPU_LOCK_HELD = "$PID"   # the selftest is our child, so it runs under this hold (gpu_guard.hpp)
  $clock = [Diagnostics.Stopwatch]::StartNew()

  if ($Corpus) {
    $made = Join-Path $logs "walk $nonAnsi"
    New-Item -ItemType Directory -Force -Path $made | Out-Null
    $walkApp = $walkExtract + $appDir.Substring($extract.Length)
    $flags = @("--layout", "new", "--selftest-package-walk", "--corpus", $Corpus, "--shots", $made)
    if ($QuestData) { $flags += "--quest", $QuestData }
    $walkData = Join-Path $logs "walk appdata $nonAnsi"
    New-Item -ItemType Directory -Force -Path $walkData | Out-Null
    $selftestData = $env:ECHO_APP_DATA
    $env:ECHO_APP_DATA = $walkData
    $walking = Start-Selftest "walk" $walkApp $flags
    $env:ECHO_APP_DATA = $selftestData
  }

  $clean = Invoke-Selftest "clean"
  Write-Output "clean folder: exit $($clean.Code)"
  $clean.Lines | ForEach-Object { Write-Output "  $_" }
  if ($clean.Code -eq 0) { $verdicts.Add("PASS  clean folder: selftest exit 0") }
  else { $verdicts.Add("FAIL  clean folder: selftest exit $($clean.Code)") }

  # Each runtime check must go red on its own when its file is gone, not only the manifest's size check.
  $runtimeArms = [ordered]@{
    "ui\lucide.ttf"             = "FAIL  ui fonts:"
    "ui\ui_text.tsv"            = "FAIL  ui text:"
    "script\script_events.tsv"  = "FAIL  script catalogue:"
    "make_kits.exe"             = "FAIL  kit and template generators:"
  }
  foreach ($file in $runtimeArms.Keys) {
    $path = Join-Path $appDir $file
    $aside = Join-Path $logs ([IO.Path]::GetFileName($file) + ".aside")
    if (-not (Test-Path -LiteralPath $path)) { $verdicts.Add("FAIL  must-fail: $file is not in the package"); continue }
    Move-Item -LiteralPath $path -Destination $aside
    $broken = Invoke-Selftest ("missing_" + [IO.Path]::GetFileNameWithoutExtension($file))
    Move-Item -LiteralPath $aside -Destination $path
    $hit = @($broken.Lines | Where-Object { $_.StartsWith($runtimeArms[$file]) })
    Write-Output "with $file removed: exit $($broken.Code); $($hit -join ' | ')"
    if ($broken.Code -eq 1 -and $hit.Count -gt 0) { $verdicts.Add("PASS  must-fail: $file removed -> exit 1, '$($runtimeArms[$file])'") }
    else { $verdicts.Add("FAIL  must-fail: $file removed -> exit $($broken.Code), no '$($runtimeArms[$file])' line") }
  }

  if ($Corpus) {
    $walk = Wait-Selftest $walking "walk" 900
    $walking = $null
    $walk.Lines | Where-Object { $_ -match "package walk|did not finish" } | ForEach-Object { Write-Output "  $_" }
    if ($walk.Code -eq 0) { $verdicts.Add("PASS  first map: a blank arena with a shape is saved and exported") }
    else { $verdicts.Add("FAIL  first map: exit $($walk.Code)") }

    if ($QuestData -and $walk.Code -eq 0) {
      $questMap = @(Get-ChildItem -LiteralPath $made -Recurse -Filter "*.quest.kfclvl" | Select-Object -First 1)
      $pcMap = Join-Path $made "package_walk for PC\package_walk.kfclvl"
      if ($questMap.Count -eq 0) { $verdicts.Add("FAIL  exported maps: there is no Quest map file") }
      else {
        $found = @(& $Checker --quest-map $questMap[0].FullName --quest-data $QuestData --pc-source $pcMap --pc-extract $Corpus)
        $rc = $LASTEXITCODE
        $found | Where-Object { $rc -ne 0 -or $_ -match "^(PASS|FAIL|SKIP|INFO)" } | ForEach-Object { Write-Output "  $_" }
        if ($rc -eq 0) { $verdicts.Add("PASS  exported maps: the package checker finds nothing wrong") }
        else { $verdicts.Add("FAIL  exported maps: the package checker exits $rc") }
      }
    }
  }

  $left = @(Get-AddedFiles $appDir)
  if ($Corpus) { $left += Get-AddedFiles $walkApp }
  if ($left.Count) { $verdicts.Add("FAIL  program folder: the editor wrote $($left -join ', ') into it") }
  else { $verdicts.Add("PASS  program folder: nothing was written into it") }

  $victim = Get-Content -LiteralPath (Join-Path $appDir "MANIFEST.txt") |
            ForEach-Object { ($_ -split "`t")[2] } | Where-Object { $_ -and $_.StartsWith("data\") } | Select-Object -First 1
  if (-not $victim) {
    $verdicts.Add("FAIL  must-fail: the manifest lists no data\ file to delete")
  } else {
    Remove-Item -LiteralPath (Join-Path $appDir $victim)
    $broken = Invoke-Selftest "missing_data"
    Write-Output "with $victim deleted: exit $($broken.Code)"
    $broken.Lines | ForEach-Object { Write-Output "  $_" }
    $named = @($broken.Lines | Where-Object { $_.StartsWith("FAIL") -and $_.Contains($victim) }).Count -gt 0
    if ($broken.Code -eq 1 -and $named) { $verdicts.Add("PASS  must-fail: $victim deleted -> exit 1, named in a FAIL line") }
    else { $verdicts.Add("FAIL  must-fail: $victim deleted -> exit $($broken.Code), named=$named (want exit 1, named)") }
  }
  Write-Output "took $([int]$clock.Elapsed.TotalSeconds) s without the wait for the graphics card"
} finally {
  if ($walking) { $walking.Kill(); $walking.Dispose() }
  Exit-GpuLock $lock
  $desktop.Dispose()
  Get-ChildItem Env: | ForEach-Object { if (-not $savedEnv.ContainsKey($_.Name)) { Remove-Item -LiteralPath ("Env:" + $_.Name) } }
  foreach ($name in $savedEnv.Keys) { Set-Item -LiteralPath ("Env:" + $name) -Value $savedEnv[$name] }
  if (-not $Keep) { Remove-Item -LiteralPath $extract, $walkExtract, $logs -Recurse -Force -ErrorAction SilentlyContinue }
}

$verdicts | ForEach-Object { Write-Output $_ }
$failed = @($verdicts | Where-Object { $_.StartsWith("FAIL") }).Count
if ($failed -eq 0) { Write-Output "VERIFY PASS"; exit 0 }
Write-Output "VERIFY FAIL ($failed)"
exit 1
