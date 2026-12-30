# Dot-sourced by tools\run_tests.ps1: per-run scratch under
# <temp>\emk2\<suite>\<pid>-<seq> is deleted when the run ends, and what a crashed run left is pruned.

# Deletes a folder tree without ever following a junction or symlink: a reparse point is unlinked
# (Directory.Delete on it removes the link only), so a fake-install junction cannot reach the target.
function Remove-ScratchTree([string] $Path) {
  if (-not (Test-Path -LiteralPath $Path)) { return }
  try {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
      if ($item.PSIsContainer) { [IO.Directory]::Delete($Path) } else { [IO.File]::Delete($Path) }
      return
    }
    if ($item.PSIsContainer) {
      foreach ($child in Get-ChildItem -LiteralPath $Path -Force) { Remove-ScratchTree $child.FullName }
      [IO.Directory]::Delete($Path)
    } else {
      if ($item.IsReadOnly) { $item.IsReadOnly = $false }
      [IO.File]::Delete($Path)
    }
  } catch { }
}

# True while a process with this pid exists that started no later than the folder was created; a
# process that started after is a reused pid, not the folder's owner.
function Test-ScratchOwnerAlive([int] $OwnerPid, [datetime] $FolderCreated) {
  $proc = Get-Process -Id $OwnerPid -ErrorAction SilentlyContinue
  if ($null -eq $proc) { return $false }
  try { return $proc.StartTime -le $FolderCreated.AddSeconds(5) } catch { return $true }
}

$script:KeptMarker = "kept.marker"

# Run folders under <temp>\emk2\<suite>\ named <pid> or <pid>-<seq> whose owner is gone and that were
# last written more than 2 hours ago are deleted; folders a failed run kept (marked) are capped at the
# newest $KeepRuns per suite and deleted after 24 hours. $Mine is never touched.
function Invoke-ScratchPrune([string] $Emk2Root, [string] $Mine = "", [int] $KeepRuns = 3) {
  if (-not (Test-Path -LiteralPath $Emk2Root)) { return }
  $cutoff = (Get-Date).AddHours(-2)
  $keptCutoff = (Get-Date).AddHours(-24)
  foreach ($suite in Get-ChildItem -LiteralPath $Emk2Root -Directory -Force -ErrorAction SilentlyContinue) {
    $kept = @()
    foreach ($run in Get-ChildItem -LiteralPath $suite.FullName -Directory -Force -ErrorAction SilentlyContinue) {
      if ($Mine -and $run.FullName -eq $Mine) { continue }
      if ($run.Name -notmatch '^(\d+)(-\d+)?$') { continue }
      if (Test-Path -LiteralPath (Join-Path $run.FullName $script:KeptMarker)) {
        if ($run.LastWriteTime -lt $keptCutoff) { Remove-ScratchTree $run.FullName } else { $kept += $run }
        continue
      }
      if ($run.LastWriteTime -gt $cutoff) { continue }
      if (Test-ScratchOwnerAlive ([int]$Matches[1]) $run.CreationTime) { continue }
      Remove-ScratchTree $run.FullName
    }
    $kept | Sort-Object LastWriteTime -Descending | Select-Object -Skip $KeepRuns | ForEach-Object { Remove-ScratchTree $_.FullName }
  }
  # Editor-side per-pid folders (<temp>\echo_<tool>_<pid>, <temp>\echo_editor\play\<pid>) follow the same rule.
  $temp = Split-Path -Parent $Emk2Root
  $pidDirs = @(Get-ChildItem -LiteralPath $temp -Directory -Force -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match '^echo_(custom_level_selftest|guidewalk|editor_bench|editor_scripts|persist_tests)_(\d+)' })
  $pidDirs += @(Get-ChildItem -LiteralPath (Join-Path $temp "echo_editor\play") -Directory -Force -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -match '^(\d+)$' })
  foreach ($dir in $pidDirs) {
    $null = $dir.Name -match '(\d+)(_\w+)?$'
    if ($dir.LastWriteTime -gt $cutoff -or (Test-ScratchOwnerAlive ([int]$Matches[1]) $dir.CreationTime)) { continue }
    Remove-ScratchTree $dir.FullName
  }
}
