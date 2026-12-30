# Copies tools\hooks\* into the hooks folder of the repository's common git dir, which every worktree
# shares. A different hook already there is kept as <name>.bak-<timestamp>. core.hooksPath is not used:
# it would hide the hooks already installed there (pre-push).
#
#   tools\install_hooks.ps1 [-Check]     -Check reports what would change and exits 1 if anything is stale
param([switch] $Check)

$ErrorActionPreference = "Stop"
$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$hooks = Join-Path (git -C $root rev-parse --path-format=absolute --git-common-dir) "hooks"
$hooksPath = git -C $root config --get core.hooksPath
if ($hooksPath) { Write-Host "WARNING  core.hooksPath is '$hooksPath': git ignores $hooks while it is set" }
$stale = 0
foreach ($source in Get-ChildItem (Join-Path $root "tools\hooks") -File) {
  $target = Join-Path $hooks $source.Name
  $exists = Test-Path $target
  if ($exists -and (Get-FileHash $target).Hash -eq (Get-FileHash $source.FullName).Hash) { Write-Host "ok        $target"; continue }
  $stale++
  if ($Check) { Write-Host ("{0}  $target" -f $(if ($exists) { "differs " } else { "missing " })); continue }
  if ($exists) {
    $backup = "$target.bak-" + (Get-Date -Format "yyyyMMdd-HHmmss")
    Copy-Item $target $backup
    Write-Host "backup    $backup"
  }
  Copy-Item $source.FullName $target
  Write-Host "installed $target"
}
if ($Check -and $stale -gt 0) { exit 1 }
exit 0
