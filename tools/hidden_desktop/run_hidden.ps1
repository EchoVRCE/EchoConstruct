# Runs one command on a private desktop, so no window it opens reaches the screen; exits with its exit code.
#
#   tools\hidden_desktop\run_hidden.ps1 [-Out f] [-Err f] [-TimeoutSeconds 900] [-WorkingDirectory d] [--] <program> [args...]
#
# Without -Out / -Err the command's stdout and stderr are printed after it exits. A timeout lists the
# visible windows left on the private desktop, kills the command and everything it started, and exits 124.
$ErrorActionPreference = "Stop"
# Parsed by hand: PowerShell's binder would take the command's own flags (--out, -Err...) as ours.
$Out = ""; $Err = ""; $TimeoutSeconds = 900; $WorkingDirectory = ""
$at = 0
while ($at -lt $args.Count) {
  $flag = [string] $args[$at]
  if ($flag -eq "--") { $at++; break }
  if ($flag -notin @("-Out", "-Err", "-TimeoutSeconds", "-WorkingDirectory") -or $at + 1 -ge $args.Count) { break }
  Set-Variable -Name $flag.Substring(1) -Value $args[$at + 1]
  $at += 2
}
$Command = @($args | Select-Object -Skip $at | ForEach-Object { [string] $_ })
$here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Definition }
. (Join-Path $here "hidden_desktop.ps1")
if ($Command.Count -eq 0) { Write-Host "usage: run_hidden.ps1 [-Out f] [-Err f] [-TimeoutSeconds n] [-WorkingDirectory d] [--] <program> [args...]"; exit 2 }
if (-not $WorkingDirectory) { $WorkingDirectory = (Get-Location).Path }

$printOut = -not $Out
$printErr = -not $Err
if ($printOut) { $Out = [System.IO.Path]::GetTempFileName() }
if ($printErr) { $Err = [System.IO.Path]::GetTempFileName() }
$program = $Command[0]
$resolved = Get-Command $program -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
if ($resolved) { $program = $resolved.Source }

$desktop = New-Object EchoTools.HiddenDesktop
try {
  $process = $desktop.Start((Join-CommandLine (@($program) + @($Command | Select-Object -Skip 1))), $WorkingDirectory,
                            [System.IO.Path]::GetFullPath($Out), [System.IO.Path]::GetFullPath($Err))
  try {
    if ($process.WaitForExit([int] $TimeoutSeconds * 1000)) { $code = $process.ExitCode }
    else {
      Write-Host "run_hidden: timed out after $TimeoutSeconds s"
      $windows = @($desktop.VisibleWindows())
      if ($windows.Count -eq 0) { Write-Host "run_hidden: no visible windows on its desktop" }
      foreach ($w in $windows) { Write-Host "run_hidden: window left open: $w" }
      $process.Kill()
      $left = $process.ActiveProcesses()
      if ($left -gt 0) { Write-Host "run_hidden: $left process(es) still running after the kill" }
      $code = 124
    }
  } finally { $process.Dispose() }
} finally { $desktop.Dispose() }

if ($printOut) { Get-Content $Out; Remove-Item $Out -ErrorAction SilentlyContinue }
if ($printErr) { Get-Content $Err | ForEach-Object { [Console]::Error.WriteLine($_) }; Remove-Item $Err -ErrorAction SilentlyContinue }
exit $code
