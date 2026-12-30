# How a check gives the editor a settings folder of its own: ECHO_APP_DATA, with Windows' own folder variables left
# alone. Never set USERPROFILE for a run: with a new folder there, NVIDIA's driver (32.0.16.1692) walked all of D: and
# removed empty folders (2026-12-24).

# The first reason why the profile folders are not the ones Windows set, or $null.
function Get-ProfileProblem {
  $logon = Get-ItemProperty -LiteralPath "HKCU:\Volatile Environment" -ErrorAction SilentlyContinue
  foreach ($name in "USERPROFILE", "LOCALAPPDATA", "APPDATA") {
    $now = [Environment]::GetEnvironmentVariable($name, "Process")
    if (-not $logon.$name) { return "Windows' own value of $name can't be read, so it can't be told whether it was changed" }
    if ($now -ne $logon.$name) { return "$name is '$now', but Windows set it to '$($logon.$name)'; start this from a normal console" }
  }
  $local = Join-Path $logon.USERPROFILE "AppData\Local"
  if (-not (Test-Path -LiteralPath $local -PathType Container)) { return "$local is missing" }
}

# The first reason not to start <exe> with ECHO_APP_DATA, or $null.
function Get-OwnAppDataProblem([string] $exe) {
  $problem = Get-ProfileProblem
  if ($problem) { return $problem }
  # An editor that doesn't know the variable would use this account's real settings.
  $bytes = [IO.File]::ReadAllBytes($exe)
  foreach ($start in 0, 1) {
    $length = ($bytes.Length - $start) -band -bnot 1
    if ([Text.Encoding]::Unicode.GetString($bytes, $start, $length).IndexOf("ECHO_APP_DATA", [StringComparison]::Ordinal) -ge 0) { return $null }
  }
  return "$exe doesn't know ECHO_APP_DATA, so it would use your own settings"
}

# Makes <folder>, which must not exist yet, the settings folder for a run of <exes>: the reason why that is impossible,
# or $null. The caller sets ECHO_APP_DATA to it only around each start: the graphics card lock stays the machine's.
function New-RunAppData([string] $folder, [string[]] $exes) {
  $problem = Get-ProfileProblem
  if ($problem) { return $problem }
  if (-not [IO.Path]::IsPathRooted($folder)) { return "the run's settings folder '$folder' is not a full path" }
  $full = [IO.Path]::GetFullPath($folder)
  foreach ($name in "EchoConstruct", "EchoEditor") {
    if ("$full\".StartsWith((Join-Path $env:LOCALAPPDATA "$name\"), [StringComparison]::OrdinalIgnoreCase)) { return "$full is inside your own settings" }
  }
  if (Test-Path -LiteralPath $full) { return "$full exists already, so the run would not start clean" }
  foreach ($exe in $exes) { $problem = Get-OwnAppDataProblem $exe; if ($problem) { return $problem } }
  try { New-Item -ItemType Directory -Path $full -ErrorAction Stop | Out-Null } catch { return "$full can't be made: $_" }
}
