# Reads the lighting-fit key marker out of an EchoConstruct.exe's bytes (src/shell-ui/app/fit_key_marker.cpp,
# LIGHTING-FIT-SHIP 4.1): "ECHOFITKEY1 scheme=<s> fit_method=<n> baker=<n> fit_code=<64 hex>;". The exe must carry
# exactly one, or no shipped fit can be tied to the code that built it.
#   tools\check_fit_marker.ps1 -Exe <path>   prints the marker's fields and section; exit 1 unless there is exactly one
#   tools\check_fit_marker.ps1 -SelfTest     one marker passes; none, two and a malformed one fail
# tools\check_package.ps1 dot-sources this file (inside a function, so these parameters never reach its own) for
# Read-FitKeyMarkers.
param(
  [string]$Exe = "",
  [switch]$SelfTest
)

$fitKeyMarkerPattern = 'ECHOFITKEY1 scheme=([!-:<-~]+) fit_method=([0-9]+) baker=([0-9]+) fit_code=([0-9a-f]{64});'

# The name of the PE section holding file offset $at, or "" when it is outside every section (or not a PE).
function Get-PeSectionAt([byte[]]$b, [int]$at) {
  if ($b.Length -lt 0x40 -or $b[0] -ne 0x4D -or $b[1] -ne 0x5A) { return "" }
  $pe = [BitConverter]::ToInt32($b, 0x3C)
  if ($pe -lt 0 -or $pe + 24 -gt $b.Length -or [BitConverter]::ToUInt32($b, $pe) -ne 0x4550) { return "" }
  $count = [BitConverter]::ToUInt16($b, $pe + 6)
  $table = $pe + 24 + [BitConverter]::ToUInt16($b, $pe + 20)
  for ($i = 0; $i -lt $count -and $table + 40 * $i + 40 -le $b.Length; $i++) {
    $s = $table + 40 * $i
    $raw = [BitConverter]::ToUInt32($b, $s + 20)
    $size = [BitConverter]::ToUInt32($b, $s + 16)
    if ($at -ge $raw -and $at -lt $raw + $size) { return [Text.Encoding]::ASCII.GetString($b, $s, 8).TrimEnd([char]0) }
  }
  return ""
}

# Every well-formed marker in the bytes, in file order.
function Read-FitKeyMarkers([byte[]]$bytes) {
  $text = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
  foreach ($m in [regex]::Matches($text, $fitKeyMarkerPattern)) {
    [pscustomobject]@{ Scheme = $m.Groups[1].Value; FitMethod = $m.Groups[2].Value; Baker = $m.Groups[3].Value
                       FitCode = $m.Groups[4].Value; Section = (Get-PeSectionAt $bytes $m.Index) }
  }
}

function Format-FitKeyMarker($marker) {
  $where = if ($marker.Section) { "section $($marker.Section)" } else { "outside every PE section" }
  return "scheme=$($marker.Scheme) fit_method=$($marker.FitMethod) baker=$($marker.Baker) fit_code=$($marker.FitCode) ($where)"
}

function Test-FitMarkerExe([string]$file) {
  $markers = @(Read-FitKeyMarkers ([IO.File]::ReadAllBytes($file)))
  $name = [IO.Path]::GetFileName($file)
  foreach ($marker in $markers) { Write-Output "marker in ${name}: $(Format-FitKeyMarker $marker)" }
  if ($markers.Count -eq 1) { Write-Output "FIT MARKER PASS" }
  elseif ($markers.Count -eq 0) { Write-Output "FAIL fit marker: $name carries no fit key marker" }
  else { Write-Output "FAIL fit marker: $name carries $($markers.Count) fit key markers, not one" }
}

function Invoke-FitMarkerSelfTest {
  $code = "0123456789abcdef" * 4
  $good = "ECHOFITKEY1 scheme=light-fit-law/1 fit_method=7 baker=22 fit_code=$code;"
  $noise = [Text.Encoding]::ASCII.GetString((0..255 | ForEach-Object { [byte]$_ }))
  $cases = [ordered]@{
    "one marker"        = @{ Text = "$noise$good`0$noise"; Want = 1 }
    "no marker"         = @{ Text = "$noise$noise"; Want = 0 }
    "two markers"       = @{ Text = "$good`0$noise$good`0"; Want = 2 }
    "short fit code"    = @{ Text = $good.Replace($code, $code.Substring(1)); Want = 0 }
    "upper-case code"   = @{ Text = $good.Replace($code, $code.ToUpperInvariant()); Want = 0 }
    "no terminator"     = @{ Text = $good.TrimEnd(';'); Want = 0 }
  }
  $bad = 0
  foreach ($name in $cases.Keys) {
    $markers = @(Read-FitKeyMarkers ([Text.Encoding]::GetEncoding(28591).GetBytes($cases[$name].Text)))
    $ok = $markers.Count -eq $cases[$name].Want
    if ($ok -and $markers.Count -eq 1) {
      $m = $markers[0]
      $ok = $m.Scheme -eq "light-fit-law/1" -and $m.FitMethod -eq "7" -and $m.Baker -eq "22" -and $m.FitCode -eq $code
    }
    if (-not $ok) { $bad++ }
    Write-Output ("{0,-5} {1}: {2} marker(s), want {3}" -f $(if ($ok) { "ok" } else { "WRONG" }), $name, $markers.Count, $cases[$name].Want)
  }
  if ($bad) { Write-Output "FIT MARKER SELFTEST FAIL ($bad case(s) wrong)"; return }
  Write-Output "FIT MARKER SELFTEST PASS"
}

if ($MyInvocation.InvocationName -ne '.') {
  if ($SelfTest) { $lines = @(Invoke-FitMarkerSelfTest) }
  elseif (-not $Exe) { Write-Output "usage: check_fit_marker.ps1 -Exe <EchoConstruct.exe> | -SelfTest"; exit 2 }
  elseif (-not (Test-Path -LiteralPath $Exe -PathType Leaf)) { $lines = @("FAIL fit marker: $Exe does not exist") }
  else { $lines = @(Test-FitMarkerExe $Exe) }
  $lines | ForEach-Object { Write-Output $_ }
  exit $(if ($lines[-1] -clike "*PASS") { 0 } else { 1 })
}
