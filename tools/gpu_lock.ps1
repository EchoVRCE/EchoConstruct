# The machine-wide GPU lock, dot-sourced by run_tests.ps1, verify_package.ps1 and light_solve.ps1 so all hold it the same way.
#
# Heavy (exclusive): a kernel mutex shared with every editor and harness on this PC, plus the lock file gpu_guard.hpp
# keeps open with no sharing. A process refused the mutex (elevated vs normal) waits on the file alone, so every holder
# takes both, mutex first. Older runners and gpu_guard.hpp take exactly this, so they are heavy holders too.
#
# Light (shared): one of $LightSlots slot mutexes, then the heavy mutex only long enough to open the same lock file with
# read/write sharing. Light holders share the file with each other; a heavy taker's no-sharing open waits until the last
# one closes it, while it holds the mutex, so no new light holder gets in: heavy waiters go first. Every part is a mutex
# or a file handle, so a holder that dies releases on process exit.
#
# $env:ECHO_GPU_MUTEX_NAME renames the whole lock (gpu_guard_tests and gpu_lock_selftest only), as in gpu_guard.hpp.

. (Join-Path $PSScriptRoot "app_data_root.ps1")

function Get-GpuLockName {
  if ($env:ECHO_GPU_MUTEX_NAME) { $env:ECHO_GPU_MUTEX_NAME } else { "Global\EchoEditorMk2.GPU" }
}

# The same path as lock_file_path() in gpu_guard.hpp.
function Get-GpuLockFilePath([string] $lockName) {
  $dir = $null
  if ($env:LOCALAPPDATA) {
    $dir = Get-EchoAppDataRoot
    if (-not (Test-Path $dir) -and -not (New-Item -ItemType Directory $dir -ErrorAction SilentlyContinue)) { $dir = $null }
  }
  if (-not $dir) { $dir = [System.IO.Path]::GetTempPath().TrimEnd([char]92) }
  Join-Path $dir (($lockName -replace '[\\/:]', '_') + ".lock")
}

# An editor that somebody is using claims the lock while it waits (interactive_claim_exists in gpu_guard.hpp): a
# named event that dies with the editor. While it exists every runner stands aside, so the editor waits at most
# for the runs already holding the lock.
function Test-GpuEditorClaim([string] $lockName) {
  $claim = $null
  try {
    if ([System.Threading.EventWaitHandle]::TryOpenExisting("$lockName.Interactive", [ref] $claim)) { $claim.Dispose(); return $true }
  } catch [System.UnauthorizedAccessException] { return $true }   # an elevated editor's claim
  return $false
}

# Polls $test every 200 ms until it returns $true, calling $onWait (the cancel check) every 5 s. $false at the
# deadline or on cancel.
function Wait-GpuTurn([scriptblock] $test, [DateTime] $deadline, [scriptblock] $onWait) {
  $since = [DateTime]::UtcNow
  for (;;) {
    if (& $test) { return $true }
    if (([DateTime]::UtcNow - $since).TotalSeconds -ge 5) {
      if ((& $onWait) -or [DateTime]::UtcNow -ge $deadline) { return $false }
      $since = [DateTime]::UtcNow
    }
  }
}

# Waits for $mutex until $deadline, never while an open editor claims the lock. $true once held (an
# abandoned mutex is ours), $false at the deadline.
function Wait-GpuMutex([System.Threading.Mutex] $mutex, [DateTime] $deadline, [scriptblock] $onWait, [string] $lockName) {
  return Wait-GpuTurn {
    if (Test-GpuEditorClaim $lockName) { Start-Sleep -Milliseconds 200; return $false }
    try { return $mutex.WaitOne(200) }
    catch [System.Threading.AbandonedMutexException] { return $true }   # its last holder died holding it: now ours
  } $deadline $onWait
}

# Names this holder for an editor that waits ("an EchoConstruct test run (<name>)"), in the record format of
# write_holder_record in gpu_guard.hpp. Its path, or $null if it could not be written.
function Write-GpuHolderRecord([string] $lockName, [string] $name) {
  $path = "{0}.holder.{1}-{2}" -f (Get-GpuLockFilePath $lockName), $PID, [guid]::NewGuid().ToString("N").Substring(0, 8)
  try {
    $created = [System.Diagnostics.Process]::GetCurrentProcess().StartTime.ToFileTimeUtc()
    [System.IO.File]::WriteAllText($path, ("{0} {1} test {2}`n" -f $PID, $created, ($name -replace '\s+', '_')))
    return $path
  } catch { return $null }
}

# Opens the lock file, no sharing for heavy, read/write sharing for light. The stream; $null at the deadline;
# "unopenable" when the file cannot be opened at all.
function Open-GpuLockFile([string] $path, [bool] $light, [DateTime] $deadline, [scriptblock] $onWait) {
  $share = if ($light) { [System.IO.FileShare]::ReadWrite } else { [System.IO.FileShare]::None }
  $access = if ($light) { [System.IO.FileAccess]::Read } else { [System.IO.FileAccess]::ReadWrite }
  for (;;) {
    try {
      return [System.IO.File]::Open($path, [System.IO.FileMode]::OpenOrCreate, $access, $share)
    } catch [System.IO.IOException] {
      if ((& $onWait) -or [DateTime]::UtcNow -ge $deadline) { return $null }
      Start-Sleep -Milliseconds 100
    } catch {
      Write-Host ("      the GPU lock file could not be opened ({0})" -f $_.Exception.Message)
      return "unopenable"
    }
  }
}

# Holds the GPU lock: exclusive, or shared with up to $LightSlots other light holders when -Light.
# $null if it stays busy for $WaitMinutes, or as soon as -Cancel (called every few seconds while waiting) returns $true.
function Enter-GpuLock([string] $name, [switch] $Light, [int] $LightSlots = 3, [int] $WaitMinutes = 30, [scriptblock] $Cancel = $null) {
  $deadline = [DateTime]::UtcNow.AddMinutes($WaitMinutes)
  $told = @{ Done = $false }
  $onWait = { if (-not $told.Done) { Write-Host ("      {0} waits for the machine-wide GPU lock (another GPU job is running)" -f $name); $told.Done = $true }; if ($Cancel) { [bool](& $Cancel) } }
  $lockName = Get-GpuLockName
  if (-not (Wait-GpuTurn { if (Test-GpuEditorClaim $lockName) { Start-Sleep -Milliseconds 200; return $false }; return $true } $deadline $onWait)) { return $null }
  $slots = @()
  $slot = $null
  if ($Light) {
    try {
      $slots = @(0..([Math]::Max(1, $LightSlots) - 1) | ForEach-Object { New-Object System.Threading.Mutex($false, "$lockName.Light.$_") })
      while (-not $slot) {
        $index = [System.Threading.WaitHandle]::WaitTimeout
        try { $index = [System.Threading.WaitHandle]::WaitAny([System.Threading.WaitHandle[]] $slots, 5000) }
        catch [System.Threading.AbandonedMutexException] { $index = $_.Exception.MutexIndex }
        if ($index -ne [System.Threading.WaitHandle]::WaitTimeout) { $slot = $slots[$index]; break }
        if ((& $onWait) -or [DateTime]::UtcNow -ge $deadline) { $slots | ForEach-Object { $_.Dispose() }; return $null }
      }
    } catch {
      $slots | ForEach-Object { $_.Dispose() }
      $slots = @()
      $slot = $null
      Write-Host ("      GPU.LOCK.FAILED: the light slot mutexes failed ({0}); {1} is admitted by the lock file alone" -f $_.Exception.Message, $name)
    }
  }
  $mutex = $null
  try {
    $mutex = New-Object System.Threading.Mutex($false, $lockName)
    if (-not (Wait-GpuMutex $mutex $deadline $onWait $lockName)) {
      $mutex.Dispose()
      Exit-GpuLock ([pscustomobject]@{ Mutex = $null; File = $null; Slot = $slot; Slots = $slots; Record = $null })
      return $null
    }
  } catch {
    if ($mutex) { $mutex.Dispose(); $mutex = $null }
    Write-Host ("      GPU.LOCK.FAILED: the machine-wide GPU mutex failed ({0}); {1} is serialized by the lock file alone" -f $_.Exception.Message, $name)
  }
  $file = Open-GpuLockFile (Get-GpuLockFilePath $lockName) ([bool]$Light) $deadline $onWait
  if ($null -eq $file) {
    if ($mutex) { $mutex.ReleaseMutex(); $mutex.Dispose() }
    Exit-GpuLock ([pscustomobject]@{ Mutex = $null; File = $null; Slot = $slot; Slots = $slots; Record = $null })
    return $null
  }
  if ($file -is [string]) {
    $file = $null
    if (-not $mutex) { Write-Host ("      {0} runs unguarded" -f $name) }
  }
  if ($Light -and $mutex) {
    # Admitted: the shared file handle is the hold now, so the next taker, light or heavy, may queue on the mutex.
    $mutex.ReleaseMutex()
    $mutex.Dispose()
    $mutex = $null
  }
  return [pscustomobject]@{ Mutex = $mutex; File = $file; Slot = $slot; Slots = $slots; Record = (Write-GpuHolderRecord $lockName $name) }
}

function Exit-GpuLock($lock) {
  if (-not $lock) { return }
  if ($lock.Record) { Remove-Item -LiteralPath $lock.Record -ErrorAction SilentlyContinue }
  if ($lock.File) { $lock.File.Dispose() }
  if ($lock.Mutex) { $lock.Mutex.ReleaseMutex(); $lock.Mutex.Dispose() }
  if ($lock.Slot) { $lock.Slot.ReleaseMutex() }
  foreach ($s in @($lock.Slots)) { if ($s) { $s.Dispose() } }
  Remove-Item Env:ECHO_GPU_LOCK_HELD -ErrorAction SilentlyContinue
}

# Why a run tagged light is really heavy, or $null. Its name, exe or arguments naming a bake, a light solve or a
# perf budget declare it heavy, as does a source of it reaching a bake entry point ($reaches gets the pattern).
$gpuHeavyRunPattern = '(?i)bake|light.?solve|bench|latency'
$gpuHeavySourcePattern = 'bake_level_probes|derive_level_lighting|GpuBaker|BakeJob|ensure_bake|bake_device|run_headless|run_bench\('
function Find-GpuHeavyEvidence($run, [scriptblock] $reaches) {
  foreach ($word in @($run.Name, $run.Exe) + @($run.Args)) {
    if ($word -match $gpuHeavyRunPattern) { return "its registration names '{0}'" -f $Matches[0] }
  }
  $hit = & $reaches $gpuHeavySourcePattern
  if ($hit) { return "its sources call {0}" -f $hit }
  return $null
}
