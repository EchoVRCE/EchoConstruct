# ship_lighting_fits.ps1 (LIGHTING-FIT-SHIP 4.3): the batch before a release. Solves every roster level with a lightmap through
# the editor's own solve path (bake_calib_tests --solve-level, one hidden child per level), classifies the attempts
# (--fit-manifest), and mirrors fits.tsv and the .lighting files into -Install. It pauses while the PC is in use.
#   -Proof       re-solves one level that runs every fit stage into a fresh -Stage and, if the bytes are identical,
#                restamps -Install\fits.tsv's #fit_code.
#   -ResetStage  clears what this script made in -Stage.
#   -SelfTest    the pause, wait-exit, pending-not-refused and refusal cases, on a fake child.
# Exit: 0 done, 1 FAIL, 3 paused past -MaxWaitMinutes (re-run resumes).
param([string] $BuildDir, [string] $Corpus, [string] $Stage, [string] $Install, [string] $Roster,
      [int] $MaxMinutesPerLevel = 90, [int] $MaxAttempts = 3, [int] $MaxWaitMinutes = 0,
      [switch] $Proof, [switch] $ResetStage, [switch] $SelfTest)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'pc_busy.ps1')
. (Join-Path $PSScriptRoot 'disk_guard.ps1')
. (Join-Path $PSScriptRoot 'own_app_data.ps1')
. (Join-Path $PSScriptRoot 'scratch_guard.ps1')
if (-not $Roster) { $Roster = Join-Path $PSScriptRoot '..\registry\level_roster.tsv' }

$script:BusyArgs = @{}
$script:PausePollSeconds = 60
$script:ChildPollMs = 2000

function Say([string] $line) { Write-Host $line }
function Full([string] $path) { [IO.Path]::GetFullPath($path).TrimEnd('\') }

function Invoke-Exe([string] $exe, [string[]] $arguments) {
  $ErrorActionPreference = 'Continue'   # PowerShell 5.1 turns a native stderr line into an error record
  $out = & $exe @arguments 2>&1 | ForEach-Object { "$_" }
  [pscustomobject]@{ Code = $LASTEXITCODE; Lines = @($out) }
}

function Get-FitKey([string] $exe) {
  $r = Invoke-Exe $exe @('--print-fit-key')
  if ($r.Code -ne 0) { throw "FAIL: $exe --print-fit-key: $($r.Lines -join ' ')" }
  $key = [ordered]@{}
  foreach ($l in $r.Lines) { $kv = $l -split "`t"; if ($kv.Count -eq 2) { $key[$kv[0]] = $kv[1] } }
  foreach ($f in 'key_scheme', 'law_key', 'fit_method', 'baker', 'fit_code') { if (-not $key.Contains($f)) { throw "FAIL: --print-fit-key printed no $f" } }
  $key
}

function Test-InsideWorktree([string] $path) {
  $dir = Full $path
  while ($dir) {
    if (Test-Path -LiteralPath (Join-Path $dir '.git')) { return $true }
    $parent = Split-Path $dir -Parent
    if ($parent -eq $dir) { break }
    $dir = $parent
  }
  $false
}

# Each returns $null when the stage may be used, else its FAIL line.
function Test-ResetStage([string] $stage, [string] $install) {
  $owner = Get-KeptFolderConflict $stage
  if ($owner) { return "FAIL: -ResetStage refuses: $owner" }
  if (Test-InsideWorktree $stage) { return "FAIL: -ResetStage refuses $stage, which is inside a git worktree" }
  if ($install -and (Full $stage) -eq (Full $install)) { return "FAIL: -ResetStage refuses $stage, which is the -Install folder" }
  $null
}
function Test-ProofStage([string] $stage) {
  if (Test-Path -LiteralPath (Join-Path $stage 'stage.key')) { return "FAIL: -Proof needs a fresh -Stage; $stage already holds a stage.key" }
  $null
}

function Reset-Stage([string] $stage) {
  foreach ($item in @('attempts', 'logs', 'no-shipped', 'user', 'appdata', 'tmp', 'fits.tsv', 'BATCH_REPORT.md', 'stage.key')) {
    $p = Join-Path $stage $item
    if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p -Recurse -Force }
  }
  Get-ChildItem -LiteralPath $stage -File -ErrorAction SilentlyContinue | Where-Object { $_.Extension -in '.lighting', '.tmp' } | Remove-Item -Force
}

function Assert-StageKey([string] $stage, $key) {
  $file = Join-Path $stage 'stage.key'
  $text = ($key.GetEnumerator() | ForEach-Object { "$($_.Key)`t$($_.Value)" }) -join "`n"
  if (-not (Test-Path -LiteralPath $file)) {
    New-Item -ItemType Directory -Force $stage | Out-Null
    [IO.File]::WriteAllText($file, $text + "`n")
    return $null
  }
  foreach ($line in [IO.File]::ReadAllLines($file)) {
    $kv = $line -split "`t"
    if ($kv.Count -eq 2 -and $key[$kv[0]] -ne $kv[1]) {
      return "FAIL: stage $stage was made for another fit key ($($kv[0]): $($kv[1]) -> $($key[$kv[0]])); pass a fresh -Stage, or -ResetStage to clear what this script made there"
    }
  }
  $null
}

function Get-FreeRamGB { [math]::Round((Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1MB, 1) }

# Waits while the PC is in use. Returns 0 when clear, 3 once -MaxWaitMinutes passes.
function Wait-PcClear([string] $reason, [int] $maxWaitMinutes) {
  $started = Get-Date
  $lastBeat = $started
  while ($reason) {
    $waited = ((Get-Date) - $started).TotalMinutes
    if ($maxWaitMinutes -gt 0 -and $waited -ge $maxWaitMinutes) { Say "paused: $reason; re-run resumes"; return 3 }
    if (((Get-Date) - $lastBeat).TotalMinutes -ge 10) { Say ("still paused after {0:N0} min: {1}" -f $waited, $reason); $lastBeat = Get-Date }
    $sleep = $script:PausePollSeconds
    if ($maxWaitMinutes -gt 0) { $sleep = [math]::Max(1, [math]::Min($sleep, [math]::Ceiling(($maxWaitMinutes - $waited) * 60))) }
    Start-Sleep -Seconds $sleep
    $reason = Get-PcBusy @script:BusyArgs
  }
  Say 'resumed: the PC is free'
  0
}

function Stop-Tree([System.Diagnostics.Process] $p) {
  if (-not $p.HasExited) { & cmd.exe /c "taskkill /T /F /PID $($p.Id) >nul 2>&1" }
  $p.WaitForExit()
}

# One child run. Returns Fitted | Refused | NoRequest | Crash | Timeout | Paused (with the busy reason).
function Invoke-Child([string] $exe, [string[]] $arguments, [string] $stage, [string] $logBase, [int] $maxMinutes) {
  $psi = New-Object System.Diagnostics.ProcessStartInfo
  $psi.FileName = $exe
  $psi.Arguments = ($arguments | ForEach-Object { if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ } }) -join ' '
  $psi.UseShellExecute = $false
  $psi.CreateNoWindow = $true
  $psi.RedirectStandardOutput = $true
  $psi.RedirectStandardError = $true
  # Not LOCALAPPDATA or TEMP: the child uses the graphics card (own_app_data.ps1).
  $appData = Join-Path (Full $stage) 'appdata'
  New-Item -ItemType Directory -Force $appData | Out-Null
  $psi.EnvironmentVariables['ECHO_APP_DATA'] = $appData
  New-Item -ItemType Directory -Force (Split-Path $logBase -Parent) | Out-Null
  $out = [IO.File]::Create("$logBase.out")
  $err = [IO.File]::Create("$logBase.err")
  $p = [System.Diagnostics.Process]::Start($psi)
  try { $p.PriorityClass = 'BelowNormal' } catch { }
  $copies = @($p.StandardOutput.BaseStream.CopyToAsync($out), $p.StandardError.BaseStream.CopyToAsync($err))
  $started = Get-Date
  $result = $null
  while (-not $p.WaitForExit($script:ChildPollMs)) {
    $busy = Get-PcBusy @script:BusyArgs
    if ($busy) { Stop-Tree $p; $script:LastKillAt = Get-Date; $result = [pscustomobject]@{ Kind = 'Paused'; Reason = $busy }; break }
    if (((Get-Date) - $started).TotalMinutes -ge $maxMinutes) { Stop-Tree $p; $result = [pscustomobject]@{ Kind = 'Timeout'; Reason = "over $maxMinutes min" }; break }
  }
  $p.WaitForExit()
  [Threading.Tasks.Task]::WaitAll($copies)
  $out.Dispose(); $err.Dispose()
  if ($result) { return $result }
  $kind = switch ($p.ExitCode) { 0 { 'Fitted' } 2 { 'Refused' } 1 { 'NoRequest' } 4 { 'Solved' } default { 'Crash' } }
  $last = @(Get-Content -LiteralPath "$logBase.out" -Tail 1 -ErrorAction SilentlyContinue)
  [pscustomobject]@{ Kind = $kind; Reason = ("exit {0}: {1}" -f $p.ExitCode, ($last -join ' ')) }
}

function Add-Attempt([string] $stage, [string] $level, [string] $fitKey, [string] $stock, [string] $code, [double] $seconds, [string] $message) {
  $file = Join-Path $stage "attempts\$level.tsv"
  New-Item -ItemType Directory -Force (Split-Path $file -Parent) | Out-Null
  $n = 1 + @(Get-Content -LiteralPath $file -ErrorAction SilentlyContinue | Where-Object { $_ }).Count
  $line = ($fitKey, $stock, $n, $code, '-', ('{0:F1}' -f $seconds), ($message -replace "[`t`r`n]", ' ')) -join "`t"
  [IO.File]::AppendAllText($file, $line + "`n")
}

# The batch loop over the pending list. $ops: ListMissing { -> @(@{Level;Attempts;Stock}) }, Exe, ChildArgs { param($level) }.
function Invoke-Batch($ops, [string] $stage, [string] $fitKey, [int] $maxMinutes, [int] $maxWaitMinutes) {
  while ($true) {
    $pending = @(& $ops.ListMissing)
    if ($pending.Count -eq 0) { return 0 }
    foreach ($item in $pending) {
      $done = $false
      while (-not $done) {
        $busy = Get-PcBusy @script:BusyArgs
        if ($busy) {
          Say "paused: $busy (before $($item.Level))"
          if ((Wait-PcClear $busy $maxWaitMinutes) -eq 3) { return 3 }
        }
        $attempt = [int] $item.Attempts + 1
        Say "solving $($item.Level), attempt $attempt"
        $t0 = Get-Date
        $log = Join-Path $stage ("logs\{0}.{1}" -f $item.Level, $attempt)
        $r = Invoke-Child $ops.Exe (& $ops.ChildArgs $item.Level) $stage $log $maxMinutes
        $seconds = ((Get-Date) - $t0).TotalSeconds
        switch ($r.Kind) {
          'Paused' {
            Say "paused: $($r.Reason) ($($item.Level), attempt $attempt discarded)"
            if ((Wait-PcClear $r.Reason $maxWaitMinutes) -eq 3) { return 3 }
          }
          'Timeout' { Add-Attempt $stage $item.Level $fitKey $item.Stock 'BATCH.TIMEOUT' $seconds $r.Reason; $done = $true }
          'Crash' { Add-Attempt $stage $item.Level $fitKey $item.Stock 'BATCH.CRASH' $seconds $r.Reason; $done = $true }
          'NoRequest' { Say "FAIL: $($item.Level) asked for no solve ($($r.Reason))"; Add-Attempt $stage $item.Level $fitKey $item.Stock 'BATCH.CRASH' $seconds $r.Reason; $done = $true }
          default { Say ("{0}: {1} after {2:N0} s" -f $item.Level, $r.Kind.ToLower(), $seconds); $done = $true }
        }
      }
    }
  }
}

function Get-Pending([string] $exe, [string] $stage, [string] $corpus, [string] $roster, [int] $maxAttempts) {
  $r = Invoke-Exe $exe @('--fit-manifest', $stage, '--corpus', $corpus, '--roster', $roster, '--list-missing', '--max-attempts', "$maxAttempts")
  if ($r.Code -ne 0) { throw "FAIL: --fit-manifest --list-missing: $($r.Lines -join ' ')" }
  $r.Lines | Where-Object { $_ -like "pending`t*" } | ForEach-Object {
    $c = $_ -split "`t"
    [pscustomobject]@{ Level = $c[1]; Attempts = [int] $c[2]; Stock = $c[3] }
  }
  $r.Lines | Where-Object { $_ -like 'removed *' -or $_ -like 'ignored *' } | ForEach-Object { Say $_ }
}

function Invoke-SelfTest([string] $buildDir, [string] $corpus, [string] $scratch, [string] $roster) {
  $fails = New-Object System.Collections.Generic.List[string]
  $check = { param([bool] $ok, [string] $what) if ($ok) { Say "  ok: $what" } else { Say "  FAIL: $what"; $fails.Add($what) } }
  $stub = Get-PcBusy
  if ("$stub" -match 'S0 stub') { Say "FAIL selftest: pc_busy.ps1 is an S0 stub; -SelfTest needs P9's helper"; return 1 }
  if (-not $scratch) { Say 'FAIL selftest: -Stage <scratch dir> is required'; return 1 }
  $refused = Clear-ScratchFolder $scratch
  if ($refused) { Say "FAIL selftest: $refused"; return 2 }
  $sleeper = Join-Path $env:SystemRoot 'System32\PING.EXE'
  $child = Join-Path $scratch 'lfship_fake_child.exe'
  $game = Join-Path $scratch 'lfship_fake_game.exe'
  Copy-Item $sleeper $child; Copy-Item $sleeper $game
  $script:BusyArgs = @{ NamePattern = '^lfship_fake_game$'; SteamAppId = $null; SteamappsMarker = ''; EditorPath = '';
                        NotificationState = $null; GameList = $null }
  & $check (-not (Get-PcBusy @script:BusyArgs)) 'the selftest view of pc_busy is clear before the fake game'

  # 1+2: a busy signal 3 s into a child kills it within 2 s and logs paused; -MaxWaitMinutes 1 then exits 3.
  $stage = Join-Path $scratch 'pause'
  $ops = @{ Exe = $child; ListMissing = { [pscustomobject]@{ Level = 'selftest_level'; Attempts = 0; Stock = 'S' } }
            ChildArgs = { param($level) @('-n', '60', '127.0.0.1') } }
  $gameStarter = Start-Process -FilePath "$env:SystemRoot\System32\cmd.exe" -WindowStyle Hidden -PassThru `
    -ArgumentList "/c ping -n 4 127.0.0.1 >nul & `"$game`" -n 120 127.0.0.1 >nul"
  $log = & { Invoke-Batch $ops $stage 'K' 90 1 } 6>&1 | ForEach-Object { "$_" }
  $code = $log[-1]
  $log | Select-Object -SkipLast 1 | ForEach-Object { Say "    | $_" }
  $gameProc = Get-Process lfship_fake_game -ErrorAction SilentlyContinue | Select-Object -First 1
  & $check ([bool]($log -match '^paused: name: lfship_fake_game.*\(selftest_level, attempt 1 discarded\)')) 'the busy child run logged paused ... attempt 1 discarded'
  & $check ($code -eq '3') "-MaxWaitMinutes 1 ends the wait with exit 3 (got $code)"
  & $check (-not (Test-Path (Join-Path $stage 'attempts\selftest_level.tsv'))) 'the killed attempt is not counted'
  if ($gameProc -and $script:LastKillAt) {
    $lag = ($script:LastKillAt - $gameProc.StartTime).TotalSeconds
    & $check ($lag -le 2.0 -and $lag -ge 0) ("the child died {0:N2} s after the fake game started (want within 2 s)" -f $lag)
    Stop-Process -Id $gameProc.Id -Force
  } else { & $check $false 'the fake game started' }
  if (-not $gameStarter.HasExited) { & cmd.exe /c "taskkill /T /F /PID $($gameStarter.Id) >nul 2>&1" }
  & $check (-not (Get-Process lfship_fake_child -ErrorAction SilentlyContinue)) 'no fake child is left running'

  # 3: a planted single deterministic attempt leaves the level pending; a reproduced one makes it refused.
  $exe = Join-Path $buildDir 'bake_calib_tests.exe'
  if (-not (Test-Path -LiteralPath $exe) -or -not $corpus) { & $check $false "bake_calib_tests.exe in -BuildDir and -Corpus are needed (case 3)" }
  else {
    $stage = Join-Path $scratch 'classify'
    $key = Get-FitKey $exe
    $fitKey = "$($key.law_key):$($key.fit_code)"
    $first = @(Get-Pending $exe $stage $corpus $roster 3)
    & $check ($first.Count -gt 0) "an empty stage lists every lightmap level as pending ($($first.Count))"
    if ($first.Count -gt 0) {
      $level = $first[0]
      $line = ($fitKey, $level.Stock, 1, 'BAKE.LIGHTING.UNUSABLE_STOCK', 'black_stock', '40.0', 'planted') -join "`t"
      New-Item -ItemType Directory -Force (Join-Path $stage 'attempts') | Out-Null
      [IO.File]::WriteAllText((Join-Path $stage "attempts\$($level.Level).tsv"), $line + "`n")
      $after = @(Get-Pending $exe $stage $corpus $roster 3) | Where-Object { $_.Level -eq $level.Level }
      & $check ($after -and $after.Attempts -eq 1) "a single deterministic attempt leaves $($level.Level) pending with 1 attempt"
      [IO.File]::AppendAllText((Join-Path $stage "attempts\$($level.Level).tsv"), ($line -replace "`t1`t", "`t2`t") + "`n")
      $again = @(Get-Pending $exe $stage $corpus $roster 3) | Where-Object { $_.Level -eq $level.Level }
      & $check (-not $again) "a reproduced deterministic attempt takes $($level.Level) off the pending list (refused)"
    }
  }

  # 4+5: -Proof wants a fresh stage; -ResetStage refuses a worktree and the -Install folder.
  $keyed = Join-Path $scratch 'keyed'
  New-Item -ItemType Directory -Force $keyed | Out-Null
  [IO.File]::WriteAllText((Join-Path $keyed 'stage.key'), "law_key`tx`n")
  & $check ("$(Test-ProofStage $keyed)" -like 'FAIL: -Proof needs a fresh -Stage*') '-Proof refuses a stage that holds a stage.key'
  & $check ($null -eq (Test-ProofStage (Join-Path $scratch 'fresh'))) '-Proof takes a fresh stage'
  $repo = Join-Path $PSScriptRoot '..\data\derived_lighting'
  & $check ("$(Test-ResetStage $repo '')" -like '*inside a git worktree') '-ResetStage refuses a stage inside a git worktree'
  & $check ("$(Test-ResetStage $keyed $keyed)" -like '*which is the -Install folder') '-ResetStage refuses the -Install folder'
  & $check ($null -eq (Test-ResetStage $keyed (Join-Path $scratch 'install'))) '-ResetStage takes a scratch stage'

  Remove-Item -LiteralPath $scratch -Recurse -Force -ErrorAction SilentlyContinue
  if ($fails.Count) { Say "FAIL ship_lighting_fits selftest: $($fails.Count) cases failed"; return 1 }
  Say 'PASS ship_lighting_fits selftest: pause, wait-exit, pending-not-refused, -Proof fresh-stage and -ResetStage refusals'
  0
}

function Invoke-Main {
  if ($SelfTest) { return Invoke-SelfTest $BuildDir $Corpus $Stage $Roster }
  foreach ($p in @{ BuildDir = $BuildDir; Corpus = $Corpus; Stage = $Stage }.GetEnumerator()) {
    if (-not $p.Value) { Say "FAIL: -$($p.Key) is required"; return 1 }
  }
  if (-not $Proof -and -not $Install) { Say 'FAIL: -Install is required'; return 1 }
  $exe = Join-Path $BuildDir 'bake_calib_tests.exe'
  if (-not (Test-Path -LiteralPath $exe)) { Say "FAIL: no bake_calib_tests.exe in $BuildDir"; return 1 }
  $why = Get-OwnAppDataProblem $exe
  if ($why) { Say "FAIL: $why"; return 1 }
  if ($ResetStage) {
    $why = Test-ResetStage $Stage $Install
    if ($why) { Say $why; return 1 }
    Reset-Stage $Stage
    Say "reset: cleared what this script made in $Stage"
  }
  if ($Proof) { $why = Test-ProofStage $Stage; if ($why) { Say $why; return 1 } }
  $key = Get-FitKey $exe
  $why = Assert-StageKey $Stage $key
  if ($why) { Say $why; return 1 }
  Assert-FreeSpace -Path $Stage -NeedGB 3 -Step 'lighting batch'
  $ram = Get-FreeRamGB
  if ($ram -lt 24) { Say "FAIL: 24 GB free RAM needed, $ram GB free"; return 1 }
  $fitKey = "$($key.law_key):$($key.fit_code)"
  $roster = $Roster
  $childArgs = { param($level) @('--solve-level', $level, '--corpus', $Corpus, '--roster', $roster, '--out', $Stage) }

  if ($Proof) {
    $r = Invoke-Exe $exe @('--proof-level', $Install)
    $line = $r.Lines | Where-Object { $_ -like "proof-level`t*" } | Select-Object -First 1
    if ($r.Code -ne 0 -or -not $line) { $r.Lines | ForEach-Object { Say $_ }; return 1 }
    $level = ($line -split "`t")[1]
    Say "proof: re-solving $level"
    $ops = @{ Exe = $exe; ChildArgs = $childArgs; ListMissing = {
      if (Test-Path -LiteralPath (Join-Path $Stage "attempts\$level.tsv")) { return }
      [pscustomobject]@{ Level = $level; Attempts = 0; Stock = '-' } } }
    $rc = Invoke-Batch $ops $Stage $fitKey $MaxMinutesPerLevel $MaxWaitMinutes
    if ($rc -ne 0) { return $rc }
    $r = Invoke-Exe $exe @('--proof-manifest', $Install, '--proof-stage', $Stage)
    $r.Lines | ForEach-Object { Say $_ }
    return [int]($r.Code -ne 0)
  }

  $ops = @{ Exe = $exe; ChildArgs = $childArgs; ListMissing = { Get-Pending $exe $Stage $Corpus $roster $MaxAttempts } }
  $rc = Invoke-Batch $ops $Stage $fitKey $MaxMinutesPerLevel $MaxWaitMinutes
  if ($rc -ne 0) { return $rc }
  $r = Invoke-Exe $exe @('--fit-manifest', $Stage, '--corpus', $Corpus, '--roster', $roster, '--max-attempts', "$MaxAttempts")
  $r.Lines | ForEach-Object { Say $_ }
  if ($r.Code -ne 0) { return 1 }
  New-Item -ItemType Directory -Force $Install | Out-Null
  Get-ChildItem -LiteralPath $Install -File | Where-Object { $_.Extension -eq '.lighting' -or $_.Name -eq 'fits.tsv' } | Remove-Item -Force
  Get-ChildItem -LiteralPath $Stage -File -Filter *.lighting | Copy-Item -Destination $Install
  Copy-Item -LiteralPath (Join-Path $Stage 'fits.tsv') -Destination $Install
  $rows = [IO.File]::ReadAllLines((Join-Path $Stage 'fits.tsv')) | Where-Object { $_ -and -not $_.StartsWith('#') } | Select-Object -Skip 1
  foreach ($row in $rows) { $c = $row -split "`t"; Say ('{0,-28} {1,-18} {2,6} s {3} attempts' -f $c[0], $c[1], $c[4], $c[5]) }
  Say "report: $(Join-Path $Stage 'BATCH_REPORT.md')"
  0
}

exit (Invoke-Main)
