# The only way a script may empty a folder it was handed: the rules of tests\scratch_guard.hpp. Dot-source it.
$ScratchMarkerName = '.echo_test_scratch'

# Why $dir can never be emptied by a script, or $null.
function Get-KeptFolderConflict([string] $dir) {
  if (-not $dir) { return 'no folder given' }
  $full = [IO.Path]::GetFullPath($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($dir)).TrimEnd('\')
  $parts = @($full.Split('\') | Where-Object { $_ })
  if ($parts.Count -lt 4) { return "$full is too close to the drive root (a scratch folder sits at least three folders deep)" }
  if ($parts -like 'ready-at-dawn-*') { return "$full is or lies inside a game's install folder" }
  for ($at = $full; $at; $at = [IO.Path]::GetDirectoryName($at)) {
    if ((Test-Path -LiteralPath $at) -and ([IO.File]::GetAttributes($at) -band [IO.FileAttributes]::ReparsePoint)) { return "$full runs through the junction or link $at" }
  }
  foreach ($kept in 'types', 'echo-game-files', 'echovr_clean_extract', 'evr_android_extract') {
    if ($parts -contains $kept) { return "$full is or lies inside a folder of extracted game files" }
  }
  if ($parts[1] -in 'Program Files', 'Program Files (x86)') { return "$full lies inside $($parts[1])" }
  $owned = @()
  if ($parts[1] -eq 'Users') {
    $userHome = $parts[0..2] -join '\'
    $owned += "$userHome\Documents", "$userHome\OneDrive\Documents", "$userHome\AppData\Local\EchoConstruct"
  }
  foreach ($folder in $owned) {
    if ("$full\".StartsWith("$folder\", 'OrdinalIgnoreCase') -or "$folder\".StartsWith("$full\", 'OrdinalIgnoreCase')) { return "$full is, holds or lies inside the user's folder $folder" }
  }
  return $null
}

# In PowerShell 5.1 Remove-Item -Recurse follows a junction, and [IO.Directory]::Delete fails on one below the top.
function Remove-ScratchItem([IO.FileSystemInfo] $item) {
  if (-not $item.PSIsContainer) { Remove-Item -LiteralPath $item.FullName -Force -ErrorAction Stop; return }
  if (-not ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    foreach ($child in Get-ChildItem -LiteralPath $item.FullName -Force -ErrorAction Stop) { Remove-ScratchItem $child }
  }
  [IO.Directory]::Delete($item.FullName, $false)
}

# Makes $dir this script's own empty folder and returns $null, or returns why it was refused with nothing deleted.
# Only an absent, empty or marked folder is taken.
function Clear-ScratchFolder([string] $dir) {
  $why = Get-KeptFolderConflict $dir
  if ($why) { return "REFUSED scratch folder: $why. Nothing was deleted." }
  $marker = Join-Path $dir $ScratchMarkerName
  if (Test-Path -LiteralPath $dir) {
    $items = @(Get-ChildItem -LiteralPath $dir -Force -ErrorAction Stop)
    if ($items.Count -and -not (Test-Path -LiteralPath $marker -PathType Leaf)) {
      return "REFUSED scratch folder: $dir holds files no script marked as its own (no $ScratchMarkerName). Nothing was deleted."
    }
    foreach ($item in $items) {
      if ($item.Name -eq $ScratchMarkerName) { continue }
      Remove-ScratchItem $item
    }
  }
  New-Item -ItemType Directory -Force -Path $dir | Out-Null
  Set-Content -LiteralPath $marker -Value 'test scratch: a test may empty this folder'
  return $null
}
