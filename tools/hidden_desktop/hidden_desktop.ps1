# Dot-source to load EchoTools.HiddenDesktop (HiddenDesktop.cs) and the argument quoting its Start takes.
if (-not ("EchoTools.HiddenDesktop" -as [type])) { Add-Type -Path (Join-Path $PSScriptRoot "HiddenDesktop.cs") }

# One argument as CommandLineToArgvW reads it back: backslashes double only before a quote.
function ConvertTo-CommandLineArg([string] $arg) {
  if ($arg -and $arg -notmatch '[\s"]') { return $arg }
  $escaped = [regex]::Replace($arg, '(\*)"', '$1$1\"')
  $escaped = [regex]::Replace($escaped, '(\+)$', '$1$1')
  return '"' + $escaped + '"'
}

function Join-CommandLine([string[]] $argv) { ($argv | ForEach-Object { ConvertTo-CommandLineArg $_ }) -join " " }

# Ends whatever a run left in its job (helpers outliving the test, or a killed test's tree) and returns
# only once they are gone or 60 s passed, so a GPU lock released after it covers no live process.
function Stop-HiddenTree($process, [string] $name) {
  $left = $process.ActiveProcesses()
  if ($left -eq 0) { return $true }
  # Printed for CPU runs too: it names no lock, so a CPU run's log cannot read as a GPU hold.
  Write-Host ("      {0} left {1} process(es) running in its job; ending them before the next run starts" -f $name, $left)
  if ($process.EndTree(60000)) { return $true }
  Write-Host ("      {0}: {1} process(es) still running 60 s after the job was ended" -f $name, $process.ActiveProcesses())
  return $false
}
