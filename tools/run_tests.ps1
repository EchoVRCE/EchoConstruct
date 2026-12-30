# Runs the tests registered in tests\tests.cmake. See docs\TESTING.md.
#
#   tools\run_tests.ps1                       the release test, under 10 minutes
#   tools\run_tests.ps1 -Only name[,name]     just these
#   tools\run_tests.ps1 -Changed              the tests that cover the files changed since main, uncommitted ones included
#   tools\run_tests.ps1 -Area quest[,scripting]   the tests of one or more src\ modules
#   options: -BuildDir <dir> (or ECHO_BUILD_DIR; default build)  -Corpus <dir> (or ECHO_CORPUS)  -Lanes 3  -List
#            -Normal   normal priority while no game runs, for a PC that is busy with other work; without it always below normal
#
# CPU tests run side by side; GPU tests one at a time under the machine-wide GPU lock, and only while no game runs.
# A WARP test draws on the processor and needs no card. An EXTRA test runs only by name. Windows open on a private desktop. Exit 0: all passed. 1: a failure.
[CmdletBinding()]
param(
  [string]   $BuildDir = "",
  [string]   $Corpus = "",
  [string[]] $Only = @(),
  [switch]   $Changed,
  [string[]] $Area = @(),
  [string]   $Base = "main",
  [int]      $Lanes = 3,
  [switch]   $Normal,
  [switch]   $List
)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
. (Join-Path $PSScriptRoot "hidden_desktop\hidden_desktop.ps1")
. (Join-Path $PSScriptRoot "pc_busy.ps1")
. (Join-Path $PSScriptRoot "gpu_lock.ps1")
. (Join-Path $PSScriptRoot "scratch_prune.ps1")
. (Join-Path $PSScriptRoot "scratch_guard.ps1")
. (Join-Path $PSScriptRoot "own_app_data.ps1")
$TimeoutSeconds = 600   # ten times the slowest test on an idle machine: only a hang reaches it

# echo_run(<name> <exe or tools script> [EXTRA] [GPU | WARP] [AREA a,b] [TIMEOUT s] <args...>)
function Read-Tests([string] $file) {
  $lineNo = 0
  foreach ($line in Get-Content -LiteralPath $file) {
    $lineNo++
    if ($line -notmatch '^\s*echo_run\(([^()#]*)\)') { continue }
    $words = [Collections.Generic.List[string]]@($Matches[1].Trim() -split '\s+')
    if ($words.Count -lt 2) { throw "${file}:$lineNo names no executable" }
    $run = [pscustomobject]@{ Name = $words[0]; Exe = $words[1]; Extra = $false; Gpu = $false; Warp = $false; Areas = @(); Timeout = $TimeoutSeconds; Args = @() }
    $words.RemoveRange(0, 2)
    if ($words.Count -and $words[0] -ceq "EXTRA") { $run.Extra = $true; $words.RemoveAt(0) }
    if ($words.Count -and $words[0] -ceq "GPU") { $run.Gpu = $true; $words.RemoveAt(0) }
    if ($words.Count -and $words[0] -ceq "WARP") { $run.Warp = $true; $words.RemoveAt(0) }
    if ($words.Count -gt 1 -and $words[0] -ceq "AREA") { $run.Areas = @($words[1] -split ","); $words.RemoveRange(0, 2) }
    if ($words.Count -gt 1 -and $words[0] -ceq "TIMEOUT") { $run.Timeout = [int]$words[1]; $words.RemoveRange(0, 2) }
    $run.Args = @($words)
    $run
  }
}

# src\<module>\... is area <module>, src\shell-ui\app\... is area app; a changed test picks its own runs.
function Select-Changed($runs) {
  $mergeBase = git -C $root merge-base $Base HEAD
  if ($LASTEXITCODE -ne 0) { throw "no merge base with $Base (pass -Base)" }
  $files = @(git -C $root diff --name-only $mergeBase) + @(git -C $root ls-files --others --exclude-standard -- src tests tools loader)
  $areas = @{}
  foreach ($f in $files) {
    if ($f -match '^src/shell-ui/app/') { $areas["app"] = $true }
    elseif ($f -match '^src/([^/]+)/') { $areas[$Matches[1]] = $true }
    elseif ($f -match '^(loader|tests/e2e_flow)/') { $areas[$Matches[1]] = $true }
    elseif ($f -match '^(tools/script-harness|data/scripts|data/templates/graphs)') { $areas["scripting"] = $true }
    elseif ($f -match '^tests/(?:.*/)?([^/]+)_main\.cpp$') { $areas["test:" + $Matches[1]] = $true }
    elseif ($f -match '^tools/([^/]+\.(?:ps1|py))$') { $areas["test:tools/" + $Matches[1]] = $true }
  }
  Write-Host ("run_tests: changed areas: {0}" -f (($areas.Keys | Sort-Object) -join ", "))
  $runs | Where-Object {
    $suite = if ($_.Exe -eq "core_tests" -and $_.Args.Count) { $_.Args[0] } else { $_.Exe }
    $areas.ContainsKey("test:$suite") -or $areas.ContainsKey("foundation") -or @($_.Areas | Where-Object { $areas.ContainsKey($_) }).Count
  }
}

$runs = @(Read-Tests (Join-Path $root "tests\tests.cmake"))
$names = @($runs | ForEach-Object { $_.Name })
$twice = @($names | Group-Object | Where-Object { $_.Count -gt 1 } | ForEach-Object { $_.Name })
if ($twice.Count) { throw "registered twice in tests.cmake: $($twice -join ', ')" }
$Only = @($Only | ForEach-Object { $_ -split "," } | Where-Object { $_ })
$unknown = @($Only | Where-Object { $names -notcontains $_ })
if ($unknown.Count) { Write-Host "FAIL  no such test: $($unknown -join ', ') (run_tests -List)"; exit 1 }
$Area = @($Area | ForEach-Object { $_ -split "," } | Where-Object { $_ })
$knownAreas = @($runs | ForEach-Object { $_.Areas } | Sort-Object -Unique)
$unknown = @($Area | Where-Object { $knownAreas -notcontains $_ })
if ($unknown.Count) { Write-Host "FAIL  no such area: $($unknown -join ', ') (there are $($knownAreas -join ', '))"; exit 1 }
if ($Only.Count) { $runs = @($runs | Where-Object { $Only -contains $_.Name }) }
elseif (-not $List) { $runs = @($runs | Where-Object { -not $_.Extra }) }
if ($Area.Count) { $runs = @($runs | Where-Object { @($_.Areas | Where-Object { $Area -contains $_ }).Count }) }
elseif ($Changed) { $runs = @(Select-Changed $runs) }
if ($List) { $runs | ForEach-Object { "{0,-5} {1,-3} {2,-28} {3}" -f $(if ($_.Extra) { "EXTRA" } else { "" }), $(if ($_.Gpu) { "GPU" } else { "" }), $_.Name, ($_.Areas -join ",") }; exit 0 }
if (-not $runs.Count) { Write-Host "run_tests: no test covers this change"; exit 0 }
$problem = Get-ProfileProblem
if ($problem) { Write-Host "FAIL  no test was started: $problem"; exit 1 }

if (-not $BuildDir) { $BuildDir = if ($env:ECHO_BUILD_DIR) { $env:ECHO_BUILD_DIR } else { Join-Path $root "build" } }
$BuildDir = (Resolve-Path $BuildDir).Path
# The game data sits beside the main checkout unless ECHO_DATA_ROOT names it.
if (-not $env:ECHO_DATA_ROOT) { $env:ECHO_DATA_ROOT = Split-Path -Parent (Split-Path -Parent (git -C $root rev-parse --path-format=absolute --git-common-dir)) }
if (-not $Corpus) { $Corpus = if ($env:ECHO_CORPUS) { $env:ECHO_CORPUS } else { Join-Path $env:ECHO_DATA_ROOT "types\echovr_clean_extract\48037dc70b0ecab2" } }
if (-not (Test-Path $Corpus)) { Write-Host "FAIL  no game data at '$Corpus' (pass -Corpus or set ECHO_CORPUS)"; exit 1 }
$env:ECHO_CORPUS = $Corpus
$questPackages = if ($env:ECHO_QUEST_PACKAGES) { $env:ECHO_QUEST_PACKAGES } else { Join-Path $env:ECHO_DATA_ROOT "types\AndroidPackahe\5932408047" }

# Scratch stays on the build's drive: a run can write gigabytes. A pass deletes it, a failure keeps its logs.
$temp = Join-Path $BuildDir "scratch\tmp"
$scratch = Join-Path $temp ("emk2\run_tests\{0}" -f $PID)
$problem = if ($scratch -notmatch '^[A-Za-z]:\\') { "the scratch folder '$scratch' is not a full path on a drive" } else { Get-KeptFolderConflict $scratch }
if ($problem) { Write-Host "FAIL  no test was started: $problem"; exit 1 }
New-Item -ItemType Directory -Force -Path (Join-Path $temp "emk2\run_tests") | Out-Null
$env:TEMP = $temp
$env:TMP = $temp
Invoke-ScratchPrune (Join-Path $temp "emk2")
Remove-ScratchTree $scratch
$logs = Join-Path $scratch "logs"
New-Item -ItemType Directory -Force -Path $logs | Out-Null
# The programs that keep settings get this run's own folder, never the user's.
$appData = Join-Path $scratch "app_data"
$exes = @("core_tests", "EchoConstruct", "mod_load" | ForEach-Object { Join-Path $BuildDir "$_.exe" } | Where-Object { Test-Path $_ })
$problem = New-RunAppData $appData $exes
if ($problem) { Write-Host "FAIL  no test was started: $problem"; exit 1 }

$tokens = @{ "<corpus>" = $Corpus; "<quest_packages>" = $questPackages; "<level>" = "mpl_arena_a"; "<parent>" = "r14_glb_global_mp"
             "<roster>" = Join-Path $root "registry\level_roster.tsv"; "<source>" = $root; "<build>" = $BuildDir; "<scratch>" = $scratch }
$unknown = @($runs | ForEach-Object { $_.Args } | ForEach-Object { [regex]::Matches($_, '<\w+>') } | ForEach-Object { $_.Value } | Where-Object { -not $tokens.ContainsKey($_) })
if ($unknown.Count) { Write-Host "FAIL  no test was started: tests.cmake uses $($unknown -join ', '), which stands for nothing"; exit 1 }
function Get-RunCommand($run) {
  $argv = @(foreach ($a in $run.Args) { foreach ($t in $tokens.Keys) { $a = $a.Replace($t, $tokens[$t]) }; $a })
  if ($run.Exe -like "*.ps1") { return Join-CommandLine (@("powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", (Join-Path $root $run.Exe)) + $argv) }
  if ($run.Exe -like "*.py") { return Join-CommandLine (@((Get-Command python).Source, (Join-Path $root $run.Exe)) + $argv) }
  $exe = Join-Path $BuildDir ("{0}.exe" -f $(if ($run.Exe -eq "echo_editor") { "EchoConstruct" } else { $run.Exe }))
  if (-not (Test-Path $exe)) { return $null }
  Join-CommandLine (@($exe) + $argv)
}

# What no test may touch: the shared game data, and the settings of the editor the user runs from this build.
$settings = @("echo_editor.ini", "echo_editor_play.ini") | ForEach-Object { Join-Path $BuildDir $_ }
function Get-SettingsState { ($settings | ForEach-Object { if (Test-Path $_) { (Get-FileHash $_).Hash } else { "none" } }) -join " " }
function Get-CorpusState {
  $n = 0; $newest = [DateTime]::MinValue
  foreach ($f in [IO.DirectoryInfo]::new($Corpus).EnumerateFiles("*", "AllDirectories")) { $n++; if ($f.LastWriteTimeUtc -gt $newest) { $newest = $f.LastWriteTimeUtc } }
  "$n files, newest $($newest.ToString('o'))"
}
$corpusBefore = Get-CorpusState
$settingsBefore = Get-SettingsState

$failed = @()
function Write-Verdict([bool] $ok, $run, [double] $seconds, [string] $detail) {
  Write-Host ("{0}  {1,-28} {2,6:N1}s  {3}" -f $(if ($ok) { "PASS" } else { "FAIL" }), $run.Name, $seconds, $detail)
  if (-not $ok) { $script:failed += $run.Name }
}
function Get-LogTail([string] $log, [bool] $ok) {
  $lines = @(Get-Content -LiteralPath $log -ErrorAction SilentlyContinue | Where-Object { $_.Trim() })
  if (-not $ok) { foreach ($l in @($lines | Where-Object { $_ -cmatch '\bFAIL' } | Select-Object -First 8)) { Write-Host "      $l" } }
  if ($lines.Count) { $last = $lines[-1].Trim(); $last.Substring(0, [Math]::Min(110, $last.Length)) } else { "" }
}

$desktop = New-Object EchoTools.HiddenDesktop
$desktop.JobMemoryLimitBytes = [uint64]12GB
$belowNormal = 0x4000
$desktop.PriorityClass = $belowNormal
$clock = [Diagnostics.Stopwatch]::StartNew()
$cpu = [Collections.Generic.Queue[object]]@($runs | Where-Object { -not $_.Gpu })
$gpu = [Collections.Generic.Queue[object]]@($runs | Where-Object { $_.Gpu })
$active = [Collections.Generic.List[object]]::new()
$gameSaid = $false
$nextGameCheck = 0.0
$nextPriorityCheck = 0.0
$ownProcesses = [pscustomobject]@{ Active = $active } | Add-Member -PassThru -MemberType ScriptMethod -Name Owns -Value {
  param([int] $id) foreach ($a in $this.Active) { if ($a.Process.Owns($id)) { return $true } }; $false }

function Start-Test($run, $lock) {
  $command = Get-RunCommand $run
  if (-not $command) { Write-Verdict $false $run 0 "not built"; if ($lock) { Exit-GpuLock $lock }; return }
  $log = Join-Path $logs ($run.Name + ".log")
  if ($lock) { $env:ECHO_GPU_LOCK_HELD = "$PID" }
  $env:ECHO_APP_DATA = $appData
  if ($run.Warp) { $env:ECHO_D3D12_WARP = "1"; $env:ECHO_GPU_MUTEX_NAME = "Local\EchoTestWarp$PID-$($run.Name)" }   # without the card, no lock on it either
  try { $process = $desktop.Start($command, $root, $log, (Join-Path $logs ($run.Name + ".err"))) }
  finally { Remove-Item Env:ECHO_GPU_LOCK_HELD, Env:ECHO_APP_DATA, Env:ECHO_D3D12_WARP, Env:ECHO_GPU_MUTEX_NAME -ErrorAction SilentlyContinue }
  $active.Add([pscustomobject]@{ Run = $run; Process = $process; Log = $log; Started = $clock.Elapsed.TotalSeconds; Lock = $lock })
}

try {
  while ($cpu.Count -or $gpu.Count -or $active.Count) {
    if ($Normal -and $clock.Elapsed.TotalSeconds -ge $nextPriorityCheck) {
      $nextPriorityCheck = $clock.Elapsed.TotalSeconds + 5
      $priority = if (Get-PcBusy -Ignore $ownProcesses) { $belowNormal } else { 0x20 }
      if ($priority -ne $desktop.PriorityClass) {
        $desktop.PriorityClass = $priority
        foreach ($a in $active) { [void]$a.Process.SetPriorityClass($priority) }
      }
    }
    while ($cpu.Count -and @($active | Where-Object { -not $_.Lock }).Count -lt $Lanes) { Start-Test $cpu.Dequeue() $null }
    $gpuBusy = @($active | Where-Object { $_.Lock }).Count -gt 0
    if (($gpu.Count -or $gpuBusy) -and $clock.Elapsed.TotalSeconds -ge $nextGameCheck) {
      $nextGameCheck = $clock.Elapsed.TotalSeconds + 5
      $holder = $active | Where-Object { $_.Lock } | Select-Object -First 1
      $game = Get-PcBusy -Ignore $ownProcesses   # play_job_tests starts a stand-in echovr.exe
      if ($game -and -not $gameSaid) { Write-Host "WAIT  GPU tests wait: $game"; $gameSaid = $true }
      if (-not $game) { $gameSaid = $false }
      if ($game -and $holder) {
        [void](Stop-HiddenTree $holder.Process $holder.Run.Name)
        $holder.Process.Dispose(); Exit-GpuLock $holder.Lock
        [void]$active.Remove($holder)
        $gpu.Enqueue($holder.Run)
      } elseif (-not $game -and -not $holder -and $gpu.Count) {
        $run = $gpu.Dequeue()
        $lock = Enter-GpuLock $run.Name
        if ($lock) { Start-Test $run $lock; $nextGameCheck = 0 } else { Write-Verdict $false $run 0 "another program held the GPU for 30 minutes" }
      }
    }
    foreach ($a in @($active)) {
      $seconds = $clock.Elapsed.TotalSeconds - $a.Started
      $exited = $a.Process.WaitForExit(0)
      $capped = $a.Process.MemoryCapHit
      if (-not $exited -and -not $capped -and $seconds -lt $a.Run.Timeout) { continue }
      $code = if ($exited) { $a.Process.ExitCode } else { -1 }
      $peak = [Math]::Round($a.Process.PeakJobMemory() / 1MB)
      $gone = $a.Process.EndTree(60000)
      $a.Process.Dispose()
      if ($a.Lock) { Exit-GpuLock $a.Lock; $nextGameCheck = 0 }
      [void]$active.Remove($a)
      $ok = $exited -and $code -eq 0 -and -not $capped -and $gone
      $why = if ($capped) { "used over 12 GB of memory" } elseif (-not $exited) { "timed out after $($a.Run.Timeout) s" } elseif (-not $gone) { "left a process that will not end" } else { "exit $code, $peak MB" }
      Write-Verdict $ok $a.Run $seconds ("{0}  {1}" -f $why, (Get-LogTail $a.Log $ok))
    }
    Start-Sleep -Milliseconds 100
  }
} finally {
  foreach ($a in $active) { $a.Process.Kill(); $a.Process.Dispose(); if ($a.Lock) { Exit-GpuLock $a.Lock } }
  $desktop.Dispose()
}

if ((Get-CorpusState) -ne $corpusBefore) { Write-Host "FAIL  a test wrote to the game data at $Corpus"; $failed += "game data" }
if ((Get-SettingsState) -ne $settingsBefore) { Write-Host "FAIL  a test changed the editor settings in $BuildDir"; $failed += "editor settings" }
$took = "{0:N0} min {1:N0} s" -f [Math]::Floor($clock.Elapsed.TotalMinutes), $clock.Elapsed.Seconds
if ($failed.Count) {
  New-Item -ItemType File -Force -Path (Join-Path $scratch $KeptMarker) | Out-Null
  Write-Host "run_tests: FAIL, $($failed.Count) of $($runs.Count) in $took ($($failed -join ', ')); logs in $logs"
  exit 1
}
Remove-ScratchTree $scratch
Write-Host "run_tests: PASS, $($runs.Count) in $took"
