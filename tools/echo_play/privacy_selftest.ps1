# Feeds a line per deny token through every output path a launch runner has (a child's stdout and stderr, the run
# folder's logs and game.log, the runner's own printed lines, filtered_tail.py) and fails if any comes out.
#   powershell -NoProfile -File privacy_selftest.ps1 [-Module <dir holding privacy_filter.ps1>] [-Mutant filter-off]
# -Mutant filter-off hands the same paths a pattern that matches nothing; it must FAIL.
param([string]$Module = $PSScriptRoot, [ValidateSet("", "filter-off")][string]$Mutant = "")
$ErrorActionPreference = "Stop"
. (Join-Path $Module "privacy_filter.ps1")
$deny = if ($Mutant -eq "filter-off") { "(?!)" } else { $PrivacyDeny }
$failed = 0
function Check([bool]$ok, [string]$what) { "  {0,-4} {1}" -f $(if ($ok) { "ok" } else { "FAIL" }), $what; if (-not $ok) { $script:failed++ } }

$scratch = Join-Path ([IO.Path]::GetTempPath()) ("emk2\privacy_selftest\{0}" -f $PID)
Remove-Item -LiteralPath $scratch -Recurse -Force -EA SilentlyContinue
New-Item -ItemType Directory -Force "$scratch\run\r1" | Out-Null
$probes = for ($i = 0; $i -lt $PrivacyDenyTokens.Count; $i++) { "EMK2-PROBE {0} leak {1}" -f $PrivacyDenyTokens[$i], $i }
$clean = "EMK2-PROBE clean line"
$all = @($probes) + $clean
$probeFile = "$scratch\probes.txt"
[IO.File]::WriteAllLines($probeFile, [string[]]$all)

try {
  $p = Start-FilteredProcess -FilePath "python" -ArgumentList @("-c", '"import sys;t=open(sys.argv[1]).read();sys.stdout.write(t);sys.stderr.write(t)"', "`"$probeFile`"") `
    -WorkingDirectory $scratch -StdoutPath "$scratch\run\r1.stdout.txt" -StderrPath "$scratch\run\r1.stderr.txt" -Deny $deny
  $p.WaitForExit()
  Check ($p.ExitCode -eq 0) "the probe child ran (rc=$($p.ExitCode))"

  foreach ($name in "game.log", "loader.log", "events.tsv", "rows.tsv") { [IO.File]::WriteAllLines("$scratch\run\r1\$name", [string[]]$all) }
  Protect-RunDir "$scratch\run" @("EMK2-PROBE") $deny

  $printed = @(& { $all; Write-Error $probes[-1] -ErrorAction Continue } *>&1 | Out-Safe $deny)

  [IO.File]::WriteAllLines("$scratch\game.log", [string[]]$all)
  [IO.File]::WriteAllLines("$scratch\allow.txt", [string[]]@("EMK2-PROBE"))
  $tail = @(& python (Join-Path $PSScriptRoot "filtered_tail.py") "$scratch\game.log" -n 0 --allow "$scratch\allow.txt")

  $channels = [ordered]@{ "child stdout" = @(Get-Content "$scratch\run\r1.stdout.txt"); "child stderr" = @(Get-Content "$scratch\run\r1.stderr.txt"); "printed lines" = $printed; "filtered_tail" = $tail }
  foreach ($f in Get-ChildItem "$scratch\run\r1" -File) { $channels["run folder $($f.Name)"] = @(Get-Content -LiteralPath $f.FullName) }
  foreach ($c in $channels.Keys) {
    $text = $channels[$c] -join "`n"
    $leaked = @($PrivacyDenyTokens | Where-Object { $text.Contains("EMK2-PROBE $_ leak") })
    Check ($leaked.Count -eq 0) ("{0}: no deny-token probe comes out ({1} of {2} did)" -f $c, $leaked.Count, $PrivacyDenyTokens.Count)
    Check ($text.Contains($clean)) "${c}: the clean probe still comes out"
  }
} finally {
  Remove-Item -LiteralPath $scratch -Recurse -Force -EA SilentlyContinue
}
if ($failed) { "privacy_selftest: FAIL ($failed)"; exit 1 }
"privacy_selftest: PASS"
