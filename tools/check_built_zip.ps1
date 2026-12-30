# The checks package.ps1 -NoGameData leaves out, on a zip that another PC built, such as GitHub's:
#   tools\check_built_zip.ps1 -Zip <zip> -BuildDir <a build of the same commit> -Corpus <game corpus> [-QuestData <dir>]
# The build folder gives lighting_ship_tooling_tests.exe and, for -QuestData, quest_export_verify.exe. Nothing in the zip changes.
# Exit 0 and a last line RELEASE READY only when every check passed.
param(
  [Parameter(Mandatory = $true)][string]$Zip,
  [Parameter(Mandatory = $true)][string]$BuildDir,
  [Parameter(Mandatory = $true)][string]$Corpus,
  [string]$QuestData = ""
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression.FileSystem
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$Zip = (Resolve-Path -LiteralPath $Zip).Path
$work = Join-Path ([IO.Path]::GetTempPath()) ("EC built " + [guid]::NewGuid().ToString("N").Substring(0, 8))
$failed = 0
function Write-Verdict([string]$what) {
  if ($LASTEXITCODE -eq 0) { Write-Output "PASS  $what" } else { Write-Output "FAIL  $what (exit $LASTEXITCODE)"; $script:failed++ }
}
try {
  [IO.Compression.ZipFile]::ExtractToDirectory($Zip, $work)
  $app = Join-Path $work "EchoConstruct"
  $ErrorActionPreference = "Continue"   # the programs warn on stderr
  & (Join-Path $app "mod_load.exe") --lift-oracle $Corpus (Join-Path $repo "tools\script-harness\catalog") (Join-Path $repo "data\script_exit_pins.tsv") `
    (Join-Path $work "verdicts") --judge-raw --jobs 5 --fingerprints (Join-Path $app "data\scripts\lift_verdicts.tsv") | Select-String "^(CHANGED|FAIL)" | ForEach-Object { $_.Line }
  Write-Verdict "the script verdicts were given for this code"
  & (Join-Path $BuildDir "lighting_ship_tooling_tests.exe") --gather-digest $Corpus --shipped (Join-Path $app "bake\derived_lighting") | Select-String "^(FAIL|NOT EVALUABLE)" | ForEach-Object { $_.Line }
  Write-Verdict "the lighting fits belong to the game's levels"
  $quest = if ($QuestData) { "-QuestData", $QuestData, "-Checker", (Join-Path $BuildDir "quest_export_verify.exe") } else { @() }
  & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "verify_package.ps1") -Zip $Zip -Corpus $Corpus @quest
  Write-Verdict "the zip works from an empty folder"
} finally {
  Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
Write-Output ("{0} sha256 {1}" -f $Zip, (Get-FileHash -LiteralPath $Zip -Algorithm SHA256).Hash.ToLowerInvariant())
if ($failed) { Write-Output "NOT READY: $failed failed"; exit 1 }
Write-Output "RELEASE READY"
exit 0
