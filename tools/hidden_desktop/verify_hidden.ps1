# Proves the hidden desktop keeps windows off screen. A child that opens a window runs on a private
# desktop while this script polls both desktops: the window must show up on the private one (the
# child really opened it) and never on the caller's, the one on screen.
#
#   tools\hidden_desktop\verify_hidden.ps1 [-Exe <test.exe> [-ExeArgs ...]]
#
# First an unshown window, then a shown one (only once the first stayed hidden), then -Exe to completion.
[CmdletBinding()]
param([string] $Exe = "", [string[]] $ExeArgs = @())
$ErrorActionPreference = "Stop"
$here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Definition }
. (Join-Path $here "hidden_desktop.ps1")
$scratch = Join-Path ([System.IO.Path]::GetTempPath()) ("verify_hidden_" + $PID)
New-Item -ItemType Directory -Force -Path $scratch | Out-Null
$failed = 0

function Watch([string] $label, [string] $commandLine, [bool] $mustOpenWindow) {
  $desktop = New-Object EchoTools.HiddenDesktop
  try {
    $process = $desktop.Start($commandLine, $scratch, (Join-Path $scratch "out.txt"), (Join-Path $scratch "err.txt"))
    $onHidden = 0; $onScreen = 0; $polls = 0
    try {
      while (-not $process.WaitForExit(50)) {
        $polls++
        if ([EchoTools.HiddenDesktop]::CallerDesktopWindowOwners() -contains $process.Id) { $onScreen++ }
        if ($desktop.WindowOwners() -contains $process.Id) { $onHidden++ }
        if ($polls -gt 1200) { $process.Kill() }
      }
      $code = $process.ExitCode
    } finally { $process.Dispose() }
  } finally { $desktop.Dispose() }
  $ok = $code -eq 0 -and $onScreen -eq 0 -and ($onHidden -gt 0 -or -not $mustOpenWindow)
  Write-Host ("{0}  {1,-34} exit {2}, {3} polls: its windows seen on the private desktop in {4}, on screen in {5}" -f
              $(if ($ok) { "PASS" } else { "FAIL" }), $label, $code, $polls, $onHidden, $onScreen)
  if (-not $ok) { $script:failed++ }
  return $ok
}

$ps = (Get-Command powershell.exe).Source
$form = 'Add-Type -AssemblyName System.Windows.Forms; $f = New-Object System.Windows.Forms.Form; $f.Text = ''verify_hidden'';'
$unshown = Join-CommandLine @($ps, "-NoProfile", "-Command", "$form [void] `$f.Handle; Start-Sleep -Seconds 3")
$shown = Join-CommandLine @($ps, "-NoProfile", "-Command", "$form `$f.Show(); Start-Sleep -Seconds 3")
# Control: the same unshown window started normally is seen on the caller's desktop, so the on-screen
# poll can see a window when there is one.
$info = New-Object System.Diagnostics.ProcessStartInfo $ps, (Join-CommandLine @("-NoProfile", "-Command", "$form [void] `$f.Handle; Start-Sleep -Seconds 3"))
$info.UseShellExecute = $false; $info.CreateNoWindow = $true
$control = [System.Diagnostics.Process]::Start($info)
$seen = 0
while (-not $control.WaitForExit(50)) { if ([EchoTools.HiddenDesktop]::CallerDesktopWindowOwners() -contains $control.Id) { $seen++ } }
Write-Host ("{0}  {1,-34} seen on the caller's desktop in {2} polls" -f $(if ($seen -gt 0) { "PASS" } else { "FAIL" }), "control: unshown window, no desktop", $seen)
if ($seen -eq 0) { $failed++ }

if (Watch "an unshown window" $unshown $true) { [void] (Watch "a shown window" $shown $true) }
else { Write-Host "SKIP  a shown window                     the unshown one was not contained" }
if ($Exe) { [void] (Watch (Split-Path -Leaf $Exe) (Join-CommandLine (@((Resolve-Path $Exe).Path) + $ExeArgs)) $false) }

# A run that hangs: its child starts a grandchild that shows a window, and both sleep. run_hidden must
# name the window, end both processes and exit 124.
$title = "verify_hidden_hang_" + $PID
$grandchild = Join-Path $scratch "hang_grandchild.ps1"
$child = Join-Path $scratch "hang_child.ps1"
Set-Content -Path $grandchild -Value ("Add-Type -AssemblyName System.Windows.Forms; `$f = New-Object System.Windows.Forms.Form; " +
                                      "`$f.Text = '$title'; `$f.Show(); Start-Sleep -Seconds 120")
Set-Content -Path $child -Value ("Start-Process powershell.exe -ArgumentList '-NoProfile','-ExecutionPolicy','Bypass','-File','$grandchild'; " +
                                 "Start-Sleep -Seconds 120")
$said = & $ps -NoProfile -ExecutionPolicy Bypass -File (Join-Path $here "run_hidden.ps1") -TimeoutSeconds 10 -- `
          $ps -NoProfile -ExecutionPolicy Bypass -File $child 2>&1 | Out-String
$code = $LASTEXITCODE
$left = @(Get-CimInstance Win32_Process -Filter "Name = 'powershell.exe'" |
          Where-Object { $_.CommandLine -and ($_.CommandLine.Contains($child) -or $_.CommandLine.Contains($grandchild)) })
$named = $said -match [regex]::Escape("window left open: `"$title`"")
$ok = $code -eq 124 -and $named -and $left.Count -eq 0 -and $said -notmatch "being used by another process"
Write-Host ("{0}  {1,-34} exit {2}, the grandchild's window named: {3}, processes left: {4}" -f
            $(if ($ok) { "PASS" } else { "FAIL" }), "a timed-out process tree", $code, $named, $left.Count)
if (-not $ok) {
  $failed++
  Write-Host $said
  $left | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

Remove-Item -Recurse -Force $scratch
Write-Host ("verify_hidden: {0}" -f $(if ($failed -eq 0) { "PASS" } else { "FAIL, $failed failed" }))
exit $(if ($failed -eq 0) { 0 } else { 1 })
