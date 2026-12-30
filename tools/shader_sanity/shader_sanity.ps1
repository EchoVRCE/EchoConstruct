# Render sanity for ported shaders: one level, its auto poses in Game View, drawn twice by the same binary --
# programs on, then every program off (ECHO_NO_SHADER_PROGRAMS=all: shader programs and dyson's backdrop
# programs fall back to the generic shading). Both captures also read back which draw wrote each pixel
# (--draw-ids); shader_sanity.py fails a pose where a ported draw is mostly black where the generic shading is not,
# or shows the editor's placeholder colours.
# The probe leg does the same for the level's reflection-probe captures: probe_capture_tests (next to -Exe) dumps
# every probe's six faces, on and off; the texels that differ are the ported draws', and a probe fails where one of
# them is NaN, infinite or negative, or more than a quarter of them are 0. Its own gates are not this tool's (it pins
# arena and dyson only), so only its dump is read. -NoProbes skips the leg; so does a level that ships no probe resource.
#
#   tools\shader_sanity\shader_sanity.ps1 -Exe <build>\EchoConstruct.exe -Out <dir> -Level <stem> [-Level ...] [-Size 1280x720] [-NoProbes]
# Every capture runs on the private desktop (tools\hidden_desktop). Exit 0 iff every level passes.
param([string]$Exe, [string]$Out, [string[]]$Level, [string]$Size = "1280x720",
      [string]$Corpus = "<ECHO_ROOT>\types\echovr_clean_extract\48037dc70b0ecab2", [switch]$NoProbes)
$ErrorActionPreference = "Stop"
$Level = @($Level | ForEach-Object { $_ -split "," } | Where-Object { $_ })   # -File binds "a,b" as one string
$hidden = Join-Path $PSScriptRoot "..\hidden_desktop\run_hidden.ps1"
. (Join-Path $PSScriptRoot '..\scratch_guard.ps1')
$probeExe = Join-Path (Split-Path -Parent $Exe) "probe_capture_tests.exe"
$failed = 0
foreach ($l in $Level) {
  $o = Join-Path $Out $l
  New-Item -ItemType Directory -Force (Join-Path $o "on"), (Join-Path $o "off") | Out-Null
  $env:ECHO_NO_SHADER_PROGRAMS = $null
  & powershell -NoProfile -ExecutionPolicy Bypass -File $hidden -Out (Join-Path $o "on.txt") -TimeoutSeconds 900 -- $Exe --capture (Join-Path $o "on") --draw-ids --level $l --auto-poses (Join-Path $o "poses.txt") --size $Size --corpus $Corpus
  $on = $LASTEXITCODE
  $env:ECHO_NO_SHADER_PROGRAMS = "all"
  & powershell -NoProfile -ExecutionPolicy Bypass -File $hidden -Out (Join-Path $o "off.txt") -TimeoutSeconds 900 -- $Exe --capture (Join-Path $o "off") --draw-ids --level $l --poses (Join-Path $o "poses.txt") --size $Size --corpus $Corpus
  $off = $LASTEXITCODE
  $env:ECHO_NO_SHADER_PROGRAMS = $null
  if ($on -ne 0 -or $off -ne 0) { Write-Host "FAIL $l capture exit on=$on off=$off"; $failed++; continue }
  & python (Join-Path $PSScriptRoot "shader_sanity.py") $o $l
  $bad = $LASTEXITCODE -ne 0
  $shipsProbes = Test-Path (Join-Path $Corpus "CGReflectionProbeResourceWin10\$l.bin")
  if (-not $NoProbes -and -not $shipsProbes) { Write-Host "note $l probes: the level ships no reflection probe resource" }
  if (-not $NoProbes -and $shipsProbes) {
    foreach ($side in "on", "off") {
      $dump = Join-Path $o "probe_$side"
      $refused = Clear-ScratchFolder $dump
      if ($refused) { Write-Host "FAIL $refused"; exit 2 }
      if ($side -eq "off") { $env:ECHO_NO_SHADER_PROGRAMS = "all" }
      & powershell -NoProfile -ExecutionPolicy Bypass -File $hidden -Out (Join-Path $o "probe_$side.txt") -TimeoutSeconds 900 -- $probeExe --corpus $Corpus --level $l --dump $dump
      $env:ECHO_NO_SHADER_PROGRAMS = $null
    }
    & python (Join-Path $PSScriptRoot "shader_sanity.py") --probes $o $l
    if ($LASTEXITCODE -ne 0) { $bad = $true }
  }
  if ($bad) { $failed++ }
}
if ($failed) { Write-Host "shader_sanity: FAIL ($failed levels)"; exit 1 }
Write-Host "shader_sanity: PASS"
