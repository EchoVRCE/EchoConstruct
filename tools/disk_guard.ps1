# Stops a build or batch step before it fills a drive. Dot-source it, then
#   Assert-FreeSpace -Path <dir> -NeedGB <n> -Step <name>
# <dir> is any path on the drive letter the step writes to; it need not exist yet. It is measured on that drive letter,
# so a folder mounted from another volume under it is not followed. UNC paths are refused (a FAIL). When the drive has
# less than <n> GB free (GB = 2^30 bytes), it prints
# "FAIL: not enough space on <drive> for <step>: needs <n> GB, has <m> GB" and exits 1.
# It never skips: a drive it cannot read is a FAIL too.
#   tools\disk_guard.ps1 -SelfTest [-Path <dir>]
# requires the FAIL and exit 1 for a -NeedGB above that drive's free space and for a UNC path, and a pass below it.
param([Alias('SelfTest')] [switch] $DiskGuardSelfTest, [Alias('Path')] [string] $DiskGuardPath)

function Get-FreeSpaceGB([string] $Path) {
  $root = [IO.Path]::GetPathRoot($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Path))
  if ($root.StartsWith('\\')) { throw 'UNC paths are not supported; pass a path on a drive letter' }
  @{ Drive = $root.TrimEnd('\'); GB = [IO.DriveInfo]::new($root).AvailableFreeSpace / 1GB }
}

function Assert-FreeSpace {
  param([Parameter(Mandatory)] [string] $Path, [Parameter(Mandatory)] [double] $NeedGB, [Parameter(Mandatory)] [string] $Step)
  try { $free = Get-FreeSpaceGB $Path }
  catch { Write-Host "FAIL: cannot read the free space for $Step at ${Path}: $($_.Exception.Message)"; exit 1 }
  # Truncated, so a drive just short of the need never prints a "has" equal to it.
  $hasGB = [math]::Floor($free.GB * 100) / 100
  if ($free.GB -lt $NeedGB) {
    Write-Host ("FAIL: not enough space on {0} for {1}: needs {2} GB, has {3:0.00} GB" -f $free.Drive, $Step, $NeedGB, $hasGB)
    exit 1
  }
  Write-Host ("disk ok: {0} has {1:0.00} GB free for {2} (needs {3} GB)" -f $free.Drive, $hasGB, $Step, $NeedGB)
}

function Invoke-DiskGuardSelfTest([string] $path) {
  if (-not $path) { $path = $PSScriptRoot }
  $free = Get-FreeSpaceGB $path
  $powershellExe = (Get-Process -Id $PID).Path
  $script = $PSCommandPath.Replace("'", "''")
  $target = $path.Replace("'", "''")
  $cases = @(
    @{ Step = 'selftest-above'; NeedGB = [math]::Ceiling($free.GB) + 100; WantExit = 1
       WantLine = '^FAIL: not enough space on ' + [regex]::Escape($free.Drive) + ' for selftest-above: needs \d+ GB, has \d+\.\d\d GB$' },
    @{ Step = 'selftest-unc'; Target = '\\localhost\D$\b'; NeedGB = 1; WantExit = 1; WantLine = '^FAIL: cannot read the free space for selftest-unc at .*: UNC paths are not supported' },
    @{ Step = 'selftest-below'; NeedGB = [math]::Floor($free.GB * 50) / 100; WantExit = 0; WantLine = '^disk ok: ' })
  $failures = 0
  foreach ($case in $cases) {
    # A child process, because the FAIL path exits the whole PowerShell.
    $caseTarget = if ($case.Target) { $case.Target.Replace("'", "''") } else { $target }
    $command = "& { . '$script'; Assert-FreeSpace -Path '$caseTarget' -NeedGB $($case.NeedGB) -Step '$($case.Step)' }"
    $out = @(& $powershellExe -NoProfile -NonInteractive -Command $command)
    $exit = $LASTEXITCODE
    $line = $out | Where-Object { $_ -match $case.WantLine } | Select-Object -First 1
    $ok = $exit -eq $case.WantExit -and $line -and -not ($case.WantExit -eq 0 -and ($out -match '^FAIL'))
    Write-Host ("{0} disk_guard: {1} (-NeedGB {2}, {3} has {4:0.00} GB): exit {5}, {6}" -f $(if ($ok) { 'PASS' } else { 'FAIL' }),
      $case.Step, $case.NeedGB, $free.Drive, $free.GB, $exit, $(if ($out) { $out -join ' | ' } else { 'no output' }))
    if (-not $ok) { $failures++ }
  }
  Write-Host ("disk_guard selftest: {0}" -f $(if ($failures -eq 0) { "PASS, $($cases.Count) checks" } else { "FAIL, $failures of $($cases.Count) checks" }))
  if ($failures -eq 0) { 0 } else { 1 }
}

if ($DiskGuardSelfTest) { exit (Invoke-DiskGuardSelfTest $DiskGuardPath) }
