# The editor's per-user folder, by the rule in src\foundation\include\echo\foundation\app_data.hpp:
# EchoConstruct, or an existing EchoEditor folder (the old name) used in place. When both exist, their
# contents decide: EchoConstruct wins once it holds the user's settings or Recovery autosaves; otherwise an
# EchoEditor holding any of the user's data wins. EchoConstruct with the app data move's marker wins outright;
# while that move is unfinished (its .migrating folder exists) EchoEditor stays. $null when LOCALAPPDATA is unset.
# ECHO_APP_DATA names the folder itself and goes before all of this; $null when it is not an absolute path.

function Test-EchoFolderHasEntries([string] $folder) {
  (Test-Path -LiteralPath $folder -PathType Container) -and
    [bool](Get-ChildItem -LiteralPath $folder -Force -ErrorAction SilentlyContinue | Select-Object -First 1)
}

function Test-EchoHoldsUserWork([string] $folder) {
  (Test-Path -LiteralPath (Join-Path $folder "echo_editor.ini") -PathType Leaf) -or
    (Test-EchoFolderHasEntries (Join-Path $folder "Recovery"))
}

function Test-EchoHoldsUserData([string] $folder) {
  (Test-EchoHoldsUserWork $folder) -or (Test-EchoFolderHasEntries (Join-Path $folder "bake-cache")) -or
    (Test-EchoFolderHasEntries (Join-Path $folder "corpus"))
}

function Get-EchoAppDataRoot {
  if ($env:ECHO_APP_DATA) { if ($env:ECHO_APP_DATA -match '^([A-Za-z]:[\\/]|\\\\)') { return $env:ECHO_APP_DATA } else { return $null } }
  if (-not $env:LOCALAPPDATA) { return $null }
  $current = Join-Path $env:LOCALAPPDATA "EchoConstruct"
  $legacy = Join-Path $env:LOCALAPPDATA "EchoEditor"
  if (-not (Test-Path -LiteralPath $legacy -PathType Container)) { return $current }
  if (-not (Test-Path -LiteralPath $current -PathType Container)) { return $legacy }
  if (Test-Path -LiteralPath (Join-Path $current ".migrated-from-EchoEditor") -PathType Leaf) { return $current }
  if (Test-Path -LiteralPath (Join-Path $current ".migrating")) { return $legacy }
  if ((Test-EchoHoldsUserWork $current) -or -not (Test-EchoHoldsUserData $legacy)) { return $current }
  $legacy
}
