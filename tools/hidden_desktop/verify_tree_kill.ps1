# Proves run_tests ends a run's whole process tree before it releases the GPU lock: a timed-out test's
# grandchild dies with it (Kill, then Stop-HiddenTree), and a helper that a finished test left running
# is ended before Stop-HiddenTree returns.
#
#   tools\hidden_desktop\verify_tree_kill.ps1
[CmdletBinding()]
param()
$ErrorActionPreference = "Stop"
$here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Definition }
. (Join-Path $here "hidden_desktop.ps1")
$scratch = Join-Path ([System.IO.Path]::GetTempPath()) ("verify_tree_kill_" + $PID)
New-Item -ItemType Directory -Force -Path $scratch | Out-Null
$out = Join-Path $scratch "out.txt"
$err = Join-Path $scratch "err.txt"
$cmd = Join-Path $env:SystemRoot "System32\cmd.exe"
$ping = "ping -n 300 127.0.0.1"
$failed = 0

function Get-ChildIds([int] $parent) {
  # conhost belongs to the console, not to the job, and closes on its own once its clients are gone.
  @(Get-CimInstance Win32_Process -Filter "ParentProcessId=$parent AND Name<>'conhost.exe'" | ForEach-Object { [int]$_.ProcessId })
}
function Test-Alive([int] $id) { [bool](Get-Process -Id $id -ErrorAction SilentlyContinue) }
function Check([bool] $ok, [string] $what) {
  Write-Host ("{0}  {1}" -f $(if ($ok) { "PASS" } else { "FAIL" }), $what)
  if (-not $ok) { $script:failed++ }
}

$desktop = New-Object EchoTools.HiddenDesktop
try {
  # A test that hangs while its child runs a grandchild: cmd -> cmd -> ping.
  $process = $desktop.Start("`"$cmd`" /c `"$cmd`" /c $ping", $scratch, $out, $err)
  $grandchildren = @()
  for ($i = 0; $i -lt 100 -and $grandchildren.Count -eq 0; $i++) {
    Start-Sleep -Milliseconds 50
    $grandchildren = @(Get-ChildIds $process.Id | ForEach-Object { Get-ChildIds $_ })
  }
  Check ($grandchildren.Count -ge 1) "timeout: the dummy grandchild runs (pid $($grandchildren -join ','))"
  Check (-not $process.WaitForExit(1000)) "timeout: the test is still running at its limit"
  $process.Kill()   # run_tests on a timeout, then its finally block:
  $ended = Stop-HiddenTree $process "timeout"
  Check ($ended -and @($grandchildren | Where-Object { Test-Alive $_ }).Count -eq 0) "timeout: the grandchild is gone before the lock would be released"
  $process.Dispose()

  # A test that exits at once but leaves a helper running: cmd starts ping and returns.
  $process = $desktop.Start("`"$cmd`" /c start `"`" /b $ping", $scratch, $out, $err)
  Check ($process.WaitForExit(10000)) "leftover: the test itself exits"
  $helpers = @()
  for ($i = 0; $i -lt 100 -and $helpers.Count -eq 0; $i++) {
    $helpers = @(Get-ChildIds $process.Id)
    if ($helpers.Count -eq 0) { Start-Sleep -Milliseconds 50 }
  }
  Check ($helpers.Count -ge 1 -and $process.ActiveProcesses() -ge 1) "leftover: its helper outlives it (pid $($helpers -join ','))"
  $ended = Stop-HiddenTree $process "leftover"
  Check ($ended -and @($helpers | Where-Object { Test-Alive $_ }).Count -eq 0) "leftover: Stop-HiddenTree returns only once the helper is gone"
  $process.Dispose()
} finally {
  $desktop.Dispose()
  Remove-Item -Recurse -Force $scratch -ErrorAction SilentlyContinue
}
Write-Host ("verify_tree_kill: {0}" -f $(if ($failed -eq 0) { "PASS" } else { "FAIL, $failed failed" }))
if ($failed -ne 0) { exit 1 }
exit 0
