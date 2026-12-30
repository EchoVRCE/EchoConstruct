# Prints the version of the next release: tools\next_version.ps1 [-Tags v1.0.0,v1.0.1] [-Source 1.0]
# CMakeLists.txt says which series this is ("1.0.0" is the series 1.0). The first release of a series gets the number written
# there, each later one a last number one higher than the highest released. For 1.1.0 or 2.0.0, write that number in CMakeLists.txt.
param(
  [string[]]$Tags,
  [string]$Source = ""
)
$ErrorActionPreference = "Stop"
if (-not $Source) {
  $text = [IO.File]::ReadAllText((Join-Path $PSScriptRoot "..\CMakeLists.txt"))
  if ($text -notmatch '(?m)^set\(ECHO_RELEASE_VERSION "([0-9]+\.[0-9]+\.[0-9]+)"\)') { throw "CMakeLists.txt sets no ECHO_RELEASE_VERSION" }
  $Source = $Matches[1]
}
if (-not $PSBoundParameters.ContainsKey("Tags")) {
  $Tags = @(& git ls-remote --tags --refs origin "v*" | ForEach-Object { ($_ -split "refs/tags/")[1] })
  if ($LASTEXITCODE -ne 0) { throw "git ls-remote failed; the released versions are unknown" }
}
$want = [version]$Source
$released = @($Tags | Where-Object { $_ -match '^v[0-9]+\.[0-9]+\.[0-9]+$' } | ForEach-Object { [version]$_.Substring(1) } | Sort-Object)
if ($released.Count) {
  $newest = $released[-1]
  if ($newest.Major -gt $want.Major -or ($newest.Major -eq $want.Major -and $newest.Minor -gt $want.Minor)) {
    throw "CMakeLists.txt says $want, but $newest is released already"
  }
  if ($newest.Major -eq $want.Major -and $newest.Minor -eq $want.Minor -and $newest -ge $want) {
    $want = New-Object version $newest.Major, $newest.Minor, ($newest.Build + 1)
  }
}
Write-Output "$want"
